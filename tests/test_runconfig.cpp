// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// RunConfigTests: central TOURMALINE_* parsing contract.
// Verifies defaults (clean env), typed parsing, and helper semantics.
// Does not depend on GPU. Each case saves/restores the vars it touches so
// ctest stays hermetic when run in one process list.

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

#include <Engine/App/RunConfig.h>
#include <Engine/RHI/vulkan_layer_filter.h>
#include <Engine/Renderer/WorldRendererSettings.h>
#include <Engine/Renderer/texture_viewer_replay.h>

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool cond, const char* name) {
    if (++g_checks, cond)
        std::cout << "PASS " << name << "\n";
    else {
        ++g_failures;
        std::cout << "FAIL " << name << "\n";
    }
}

#if defined(_WIN32)
void SetVar(const char* n, const char* v) {
    _putenv_s(n, v);
}
void UnsetVar(const char* n) {
    _putenv_s(n, "");
}
#else
void SetVar(const char* n, const char* v) {
    setenv(n, v, 1);
}
void UnsetVar(const char* n) {
    unsetenv(n);
}
#endif

} // namespace

int main() {
    {
        using namespace tour::shadow_pages;
        UnsetVar("TOURMALINE_SHADOW_MAPS");
        UnsetVar("TOURMALINE_SHADOW_PAGE_METRES");
        UnsetVar("TOURMALINE_CINEMATIC_SHADOWS");
        const auto defaults = tour::RunConfig::Parse();
        Check(defaults.shadowMaps == Mode::Cascades && !defaults.cinematicShadows,
              "shadows.cascades-default");
        SetVar("TOURMALINE_SHADOW_MAPS", "camera");
        SetVar("TOURMALINE_SHADOW_PAGE_METRES", "24");
        SetVar("TOURMALINE_CINEMATIC_SHADOWS", "1");
        const auto camera = tour::RunConfig::Parse();
        Check(camera.shadowMaps == Mode::Camera && camera.cinematicShadows &&
                  camera.shadowPageMetres == 24.f,
              "shadows.camera-preset");
        SetVar("TOURMALINE_SHADOW_MAPS", "feedback");
        SetVar("TOURMALINE_SHADOW_PAGE_METRES", "nan");
        const auto gpu = tour::RunConfig::Parse();
        Check(gpu.shadowMaps == Mode::Feedback && gpu.shadowPageMetres == 40.f,
              "shadows.feedback-invalid-width");
        UnsetVar("TOURMALINE_SHADOW_MAPS");
        UnsetVar("TOURMALINE_SHADOW_PAGE_METRES");
        UnsetVar("TOURMALINE_CINEMATIC_SHADOWS");

        Table pages;
        const glm::vec3 sun(0, -1, 0), focus(-3405, 42, 10053);
        auto select = [&](uint64_t frame, bool cut = false) {
            pages.Select(Mode::Feedback, sun, focus, 40.f, frame, cut, 1.f / 24.f);
        };
        select(1);
        const auto cold = pages.request;
        const auto keys = pages.entries;
        const auto matrix = pages.PageMatrix(0, focus, 360.f, 500.f);
        const auto local = matrix * glm::vec4(focus, 1);
        Check(pages.entries[0].page == glm::ivec2(glm::floor(pages.Address(focus))) &&
                  std::abs(local.x) < 1.f && std::abs(local.y) < 1.f && local.z > 0 && local.z < 1,
              "shadows.cold-signed-key-and-depth");
        auto neighbour = pages;
        ++neighbour.entries[0].page.x;
        const auto adjacent = neighbour.PageMatrix(0, focus, 360.f, 500.f);
        const auto step = (matrix - adjacent) * glm::vec4(focus, 1);
        Check(std::abs(step.x * 1024.f - 1920.f) < .02f && step.y == 0.f,
              "shadows.adjacent-texel-alignment");
        select(2);
        Check(pages.matched == 3 && pages.entries[1].page == keys[1].page &&
                  matrix == pages.PageMatrix(0, focus + glm::vec3(2, 0, 2), 360.f, 500.f),
              "shadows.stable-light-grid");
        std::array<uint32_t, Bins> feedback{};
        feedback[Side + 4] = 900;
        pages.Accept(cold, feedback);
        select(3);
        Check(pages.feedback && pages.matched == 2 && pages.covered == 0,
              "shadows.fade-before-eviction");
        for (auto frame = 4; frame <= 6; ++frame)
            select(frame);
        Check(pages.covered == 900 && pages.samples == 900 && pages.entries[0].page == keys[0].page,
              "shadows.resident-after-fade");
        const auto newer = pages.request;
        pages.Accept(newer, feedback);
        pages.Accept(cold, feedback);
        Check(pages.completed.frame == newer.frame, "shadows.ignore-out-of-order");
        select(14);
        Check(!pages.feedback, "shadows.stale-feedback");
        select(15, true);
        pages.Accept(newer, feedback);
        select(16);
        Check(!pages.feedback && pages.entries[0].blend == 1 && pages.epoch != cold.epoch,
              "shadows.ignore-pre-cut-feedback");
        const auto epoch = pages.epoch;
        pages.Select(Mode::Feedback, glm::vec3(1, -1, 0), focus, 40.f, 17, false, .01f);
        Check(pages.epoch != epoch && pages.matched == 0, "shadows.light-change-invalidates");
        pages.Select(Mode::Camera, sun, focus, 32.f, 18, false, .01f);
        Check(!pages.request.enabled && !pages.feedback && pages.matched == 0,
              "shadows.camera-independent-of-readback");
    }
    {
        const auto all = tour::VisibilityPolicy{}.Resolve(true, true);
        Check(all.taskTemporal && all.indexedTemporal && !all.taskTerrain && all.placement &&
                  all.terrainPatches && all.mirror,
              "visibility.defaults");
        SetVar("TOURMALINE_SCENE_VISIBILITY", "terrain");
        SetVar("TOURMALINE_PLACEMENT_HIZ", "0");
        SetVar("TOURMALINE_MIRROR_HIZ", "off");
        SetVar("TOURMALINE_TERRAIN_HIZ", "0");
        SetVar("TOURMALINE_TASK_NO_HIZ", "0");
        const auto policy = tour::RunConfig::Parse().visibility;
        const auto terrain = policy.Resolve(true, true);
        Check(terrain.taskTerrain && !terrain.taskTemporal && !terrain.indexedTemporal &&
                  !terrain.terrainPatches && !terrain.placement && !terrain.mirror &&
                  terrain.NeedsTerrainDepthPyramid(true, false) &&
                  !terrain.NeedsTerrainDepthPyramid(false, true),
              "visibility.task-only");
        Check(!policy.Resolve(true, false).NeedsTerrainDepthPyramid(true, true),
              "visibility.no-terrain");
        const auto disabled = tour::VisibilityPolicy{}.Resolve(false, true);
        Check(!disabled.NeedsTerrainDepthPyramid(true, true) && !disabled.mirror &&
                  !disabled.taskTemporal && !disabled.indexedTemporal,
              "visibility.master-off");
        SetVar("TOURMALINE_SCENE_VISIBILITY", "temporal");
        SetVar("TOURMALINE_GPU_SCENE_TEMPORAL", "1");
        SetVar("TOURMALINE_TASK_NO_HIZ", "1");
        SetVar("TOURMALINE_PLACEMENT_HIZ", "on");
        const auto indexed = tour::RunConfig::Parse().visibility.Resolve(true, true);
        Check(!indexed.taskTemporal && indexed.indexedTemporal && indexed.placement &&
                  !indexed.NeedsTerrainDepthPyramid(true, false) &&
                  indexed.NeedsTerrainDepthPyramid(false, true),
              "visibility.independent");
        for (const char* key : {"TOURMALINE_SCENE_VISIBILITY",
                                "TOURMALINE_TASK_NO_HIZ",
                                "TOURMALINE_GPU_SCENE_TEMPORAL",
                                "TOURMALINE_PLACEMENT_HIZ",
                                "TOURMALINE_TERRAIN_HIZ",
                                "TOURMALINE_MIRROR_HIZ"})
            UnsetVar(key);
    }
    {
        tour::WorldRendererSettings settings;
        Check(settings.NearDdgiEnabled(), "settings.sh9-near-ddgi-default");
        settings.SetNearDdgiEnabled(false);
        Check(!settings.NearDdgiEnabled() && settings.DiffuseProbesEnabled(),
              "settings.near-ddgi-independent-of-sh9");
        SetVar("TOURMALINE_DDGI", " baked ");
        const auto pages = tour::RunConfig::Parse();
        Check(pages.ddgiBakedOnly && !pages.ddgi, "settings.ddgi-pages-only");
        SetVar("TOURMALINE_DDGI", "1");
        const auto full = tour::RunConfig::Parse();
        Check(!full.ddgiBakedOnly && full.ddgi == tour::OnOffPin::On, "settings.ddgi-full");
        SetVar("TOURMALINE_DDGI", "0");
        Check(tour::RunConfig::Parse().ddgi == tour::OnOffPin::Off, "settings.ddgi-off");
        UnsetVar("TOURMALINE_DDGI");
        Check(settings.DdgiSkyFallback(), "settings.ddgi-sky-default");
        settings.SetDdgiSkyFallback(false);
        Check(!settings.DdgiSkyFallback() && settings.DiffuseProbesEnabled(),
              "settings.ddgi-sky-independent");
        SetVar("TOURMALINE_DDGI_FINE_ONLY", "off");
        Check(!tour::RunConfig::Parse().ddgiFineOnly, "settings.ddgi-coarse-opt-in");
        UnsetVar("TOURMALINE_DDGI_FINE_ONLY");
        Check(tour::RunConfig::Parse().ddgiFineOnly, "settings.ddgi-fine-default");
        SetVar("TOURMALINE_DDGI_SKY_FALLBACK", "off");
        Check(tour::RunConfig::Parse().ddgiSkyFallback == false, "settings.ddgi-sky-off");
        SetVar("TOURMALINE_DDGI_SKY_FALLBACK", "1");
        Check(tour::RunConfig::Parse().ddgiSkyFallback == true, "settings.ddgi-sky-on");
        SetVar("TOURMALINE_DDGI_SKY_FALLBACK", "invalid");
        Check(!tour::RunConfig::Parse().ddgiSkyFallback.has_value(), "settings.ddgi-sky-invalid");
        UnsetVar("TOURMALINE_DDGI_SKY_FALLBACK");
        Check(!tour::RunConfig::Parse().ddgiSkyFallback.has_value(), "settings.ddgi-sky-unset");
        Check(settings.DdgiShadowLift() == 0.f, "settings.ddgi-linear-default");
        Check(settings.SetDdgiShadowLift(0.65f) && settings.DdgiShadowLift() == 0.65f,
              "settings.ddgi-lift-opt-in");
        Check(settings.SetDdgiShadowLift(0.f) && !settings.SetDdgiShadowLift(NAN) &&
                  !settings.SetDdgiShadowLift(1.1f) && settings.DdgiShadowLift() == 0.f,
              "settings.ddgi-linear");
        SetVar("TOURMALINE_DDGI_SHADOW_LIFT", "0.5");
        Check(tour::RunConfig::Parse().ddgiShadowLift == 0.5f, "settings.ddgi-shadow-lift");
        SetVar("TOURMALINE_DDGI_SHADOW_LIFT", "0.5x");
        Check(!tour::RunConfig::Parse().ddgiShadowLift, "settings.ddgi-bad-lift");
        UnsetVar("TOURMALINE_DDGI_SHADOW_LIFT");
        SetVar("TOURMALINE_DDGI_BOUNCES", "0");
        Check(tour::RunConfig::Parse().ddgiBounces == 0, "settings.ddgi-no-secondary");
        SetVar("TOURMALINE_DDGI_BOUNCES", "6");
        Check(tour::RunConfig::Parse().ddgiBounces == 6, "settings.ddgi-bounce-limit");
        SetVar("TOURMALINE_DDGI_BOUNCES", "7");
        Check(tour::RunConfig::Parse().ddgiBounces == 3, "settings.ddgi-bad-bounce-count");
        UnsetVar("TOURMALINE_DDGI_BOUNCES");
        SetVar("TOURMALINE_DDGI_PAGE_CASCADES", "2");
        Check(tour::RunConfig::Parse().ddgiPageCascades == 2, "settings.ddgi-coarse-pages");
        SetVar("TOURMALINE_DDGI_PAGE_CASCADES", "3");
        Check(tour::RunConfig::Parse().ddgiPageCascades == 1, "settings.ddgi-invalid-cascades");
        UnsetVar("TOURMALINE_DDGI_PAGE_CASCADES");
        SetVar("TOURMALINE_DDGI_BAKE_SOLAR", "bakes/solar");
        Check(tour::RunConfig::Parse().ddgiSolarBakeDir == "bakes/solar", "settings.ddgi-solar");
        UnsetVar("TOURMALINE_DDGI_BAKE_SOLAR");
        SetVar("TOURMALINE_DDGI_BAKE_PLAN", "  district/pages.txt  ");
        SetVar("TOURMALINE_DDGI_STREAM_RADIUS", " 128.5 ");
        auto district = tour::RunConfig::Parse();
        Check(district.ddgiBakePlan == "district/pages.txt" && district.ddgiStreamRadius == 128.5f,
              "settings.ddgi-district");
        for (auto bad : {"-1", "12m", "2048.1", "nan", "inf"}) {
            SetVar("TOURMALINE_DDGI_STREAM_RADIUS", bad);
            Check(tour::RunConfig::Parse().ddgiStreamRadius == 0.f, "settings.ddgi-bad-radius");
        }
        UnsetVar("TOURMALINE_DDGI_BAKE_PLAN");
        UnsetVar("TOURMALINE_DDGI_STREAM_RADIUS");
        SetVar("TOURMALINE_MAP_STREAMING_RADIUS", " 1200.5 ");
        Check(tour::RunConfig::Parse().mapStreamingRadius == 1200.5f, "settings.district-radius");
        SetVar("TOURMALINE_MAP_STREAMING_RADIUS", "0");
        Check(tour::RunConfig::Parse().mapStreamingRadius == 0.f, "settings.map-zero-radius");
        for (auto bad : {"-1", "nan", "inf", "42m", "1e90", ""}) {
            SetVar("TOURMALINE_MAP_STREAMING_RADIUS", bad);
            Check(tour::RunConfig::Parse().mapStreamingRadius < 0.f,
                  "settings.bad-district-radius");
        }
        UnsetVar("TOURMALINE_MAP_STREAMING_RADIUS");
        Check(tour::RunConfig::Parse().mapStreamingRadius < 0.f,
              "settings.default-district-radius");
        auto& water = settings.Water();
        const tour::RiverPoint channel[] = {{0, 35, 0, 4}, {12, 33, 2, 6}, {25, 29, 8, 9}};
        const tour::RiverPoint flat[] = {{0, 10, 0, 2}, {0, 10, 12, 4}};
        const tour::RiverPoint reversal[] = {{0, 3, 0, 1}, {5, 2, 0, 1}, {1, 1, 0, 1}};
        Check(water.AddRiver(channel, 3.5f, 1.2f) && water.AddRiver(flat, 0, 0) &&
                  water.Rivers().size() == 3 && water.Rivers()[1].speed == 3.5f &&
                  water.Rivers()[1].foam == 1.2f && water.Rivers()[2].start.distance == 0 &&
                  water.Rivers()[2].end.grade == 0 && water.Rivers()[2].end.acrossX == -2,
              "settings.independent-rivers");
        Check(!water.AddRiver(reversal) && !water.AddRiver(flat, NAN) &&
                  !water.AddRiver(flat, 1, -1) && water.Rivers().size() == 3,
              "settings.reject-river-without-partial-append");
        water.ClearRivers();
        Check(water.Rivers().empty(), "settings.clear-rivers");
        Check(settings.DetailRadius() == 100.0f && settings.SetDetailRadius(0.0f) &&
                  settings.DetailRadius() == 0.0f && settings.SetDetailRadius(85.5f),
              "settings.detail-radius-live");
        Check(!settings.SetDetailRadius(-1) && !settings.SetDetailRadius(NAN) &&
                  !settings.SetDetailRadius(INFINITY) && settings.DetailRadius() == 85.5f,
              "settings.detail-radius-rejects-invalid");
        glm::mat4 shot(1.0f);
        Check(settings.WarmTextureStreaming(shot, shot, 1.0f, 20) &&
                  settings.TextureWarmupFramesLeft() == 20,
              "settings.warm-shot-window");
        Check(!settings.WarmTextureStreaming(shot, -1.0f) &&
                  !settings.WarmTextureStreaming(shot, NAN) &&
                  !settings.WarmTextureStreaming(shot, 0.5f, 0) &&
                  !settings.WarmTextureStreaming(glm::mat4(0), 0.5f) &&
                  settings.TextureWarmupFramesLeft() == 20,
              "settings.warm-shot-invalid-preserves-previous");
        shot[0][2] = INFINITY;
        Check(!settings.WarmTextureStreaming(shot, 1.0f), "settings.warm-shot-invalid-matrix");
        settings.CancelTextureWarmup();
        Check(settings.TextureWarmupFramesLeft() == 0, "settings.warm-shot-cancel");
        SetVar("TOURMALINE_BISTRO_TERRAIN", "1");
        SetVar("TOURMALINE_BISTRO_TERRAIN_ZONES", "1");
        SetVar("TOURMALINE_FOREST_DESCENT", "1");
        UnsetVar("TOURMALINE_VOLUMETRIC");
        const auto plain = tour::RunConfig::Parse();
        Check(!plain.terrainEcotopes && !plain.terrainCascades && !plain.placementPrototype &&
                  !plain.volumetric && plain.worldStartSeconds == 0.f,
              "settings.project-pins-do-not-affect-engine");
        UnsetVar("TOURMALINE_BISTRO_TERRAIN");
        UnsetVar("TOURMALINE_BISTRO_TERRAIN_ZONES");
        UnsetVar("TOURMALINE_FOREST_DESCENT");
        tour::AtmosphereSettings atmosphere;
        Check(atmosphere.ObserverKm(6500) == .002f && atmosphere.distanceScale == 1 &&
                  atmosphere.heightScale == 1 && atmosphere.aerialPerspective == 0,
              "atmosphere.original-scale");
        atmosphere.referenceY = 30;
        atmosphere.cameraAltitude = 1;
        atmosphere.heightScale = 4;
        Check(std::abs(atmosphere.ObserverKm(280) - 1.f) < 1e-5f &&
                  atmosphere.ObserverKm(-100) == .002f && atmosphere.ObserverKm(50000) == 90.f,
              "atmosphere.camera-relative-altitude");
        SetVar("TOURMALINE_ATMOSPHERE_DISTANCE", " 6.5 ");
        SetVar("TOURMALINE_ATMOSPHERE_HEIGHT", "0");
        SetVar("TOURMALINE_ATMOSPHERE_MIE", "0");
        SetVar("TOURMALINE_ATMOSPHERE_G", "nan");
        SetVar("TOURMALINE_ATMOSPHERE_AERIAL", "0.625");
        const auto airPins = tour::RunConfig::Parse();
        airPins.atmosphere.Apply(atmosphere);
        Check(atmosphere.distanceScale == 6.5f && atmosphere.heightScale == 4 &&
                  atmosphere.aerialPerspective == .625f && atmosphere.mie == 0 &&
                  atmosphere.anisotropy == .76f,
              "atmosphere.independent-override-and-bad-values");
        atmosphere.distanceScale = std::nanf("");
        atmosphere.mieHeightKm = -1.f;
        Check(atmosphere.Sanitized().distanceScale == 1 &&
                  atmosphere.Sanitized().mieHeightKm == .05f,
              "atmosphere.game-safety");
        for (const auto& p : tour::AtmosphereParameters)
            UnsetVar(p.pin);
        SetVar("TOURMALINE_WEATHER", "storm");
        Check(tour::RunConfig::Parse().weatherProfile == tour::worldchannels::WeatherState::Storm,
              "settings.light-rain");
        SetVar("TOURMALINE_WEATHER", "heavyStorm");
        Check(tour::RunConfig::Parse().weatherProfile ==
                  tour::worldchannels::WeatherState::HeavyStorm,
              "settings.heavy-rain");
        SetVar("TOURMALINE_WEATHER", "typo");
        Check(!tour::RunConfig::Parse().weatherProfile, "settings.invalid-weather");
        UnsetVar("TOURMALINE_WEATHER");
        SetVar("TOURMALINE_TIME_OF_DAY", "24");
        SetVar("TOURMALINE_DAY_SECONDS", "120");
        SetVar("TOURMALINE_DAY_PROBES", "day.givolume");
        UnsetVar("TOURMALINE_NIGHT_PROBES");
        const auto noon = tour::RunConfig::Parse();
        Check(noon.timeOfDay == 0.f && noon.daySeconds == 120.f && noon.dayProbes.empty(),
              "settings.clock-wrap-and-incomplete-pair");
        SetVar("TOURMALINE_NIGHT_PROBES", "night.givolume");
        SetVar("TOURMALINE_TIME_OF_DAY", "25");
        SetVar("TOURMALINE_DAY_SECONDS", "nan");
        const auto pair = tour::RunConfig::Parse();
        Check(!pair.timeOfDay && !pair.daySeconds && pair.nightProbes == "night.givolume" &&
                  pair.dayProbes == "day.givolume",
              "settings.clock-validation");
        UnsetVar("TOURMALINE_TIME_OF_DAY");
        UnsetVar("TOURMALINE_DAY_SECONDS");
        UnsetVar("TOURMALINE_DAY_PROBES");
        UnsetVar("TOURMALINE_NIGHT_PROBES");
        SetVar("TOURMALINE_DETAIL_RADIUS", " 80.5 ");
        const auto run = tour::RunConfig::Parse();
        Check(run.detailRadius == 80.5f, "settings.detail-startup");
        SetVar("TOURMALINE_PLACEMENT_DIAG", "1");
        Check(tour::RunConfig::Parse().placementDiag, "settings.placement-diag");
        UnsetVar("TOURMALINE_PLACEMENT_DIAG");
        Check(!tour::RunConfig::Parse().placementDiag, "settings.placement-diag-default-off");
        SetVar("TOURMALINE_CANOPY_DEPTH_PREPASS", "1");
        Check(tour::RunConfig::Parse().canopyDepthPrepass == true, "settings.canopy-depth-prepass");
        SetVar("TOURMALINE_CANOPY_DEPTH_PREPASS", "0");
        Check(tour::RunConfig::Parse().canopyDepthPrepass == false, "settings.canopy-depth-single");
        UnsetVar("TOURMALINE_CANOPY_DEPTH_PREPASS");
        Check(!tour::RunConfig::Parse().canopyDepthPrepass, "settings.canopy-depth-auto");
        SetVar("TOURMALINE_PLACEMENT_OPAQUE_MESH", "1");
        SetVar("TOURMALINE_PLACEMENT_CARD_MESH", "1");
        Check(tour::RunConfig::Parse().placementOpaqueMesh, "settings.placement-opaque-opt-in");
        Check(tour::RunConfig::Parse().placementCardMesh, "settings.placement-card-opt-in");
        SetVar("TOURMALINE_PLACEMENT_OPAQUE_MESH", "0");
        SetVar("TOURMALINE_PLACEMENT_CARD_MESH", "0");
        Check(!tour::RunConfig::Parse().placementOpaqueMesh, "settings.placement-opaque-off");
        Check(!tour::RunConfig::Parse().placementCardMesh, "settings.placement-card-off");
        UnsetVar("TOURMALINE_PLACEMENT_OPAQUE_MESH");
        UnsetVar("TOURMALINE_PLACEMENT_CARD_MESH");
        Check(!tour::RunConfig::Parse().placementOpaqueMesh, "settings.placement-opaque-default");
        Check(!tour::RunConfig::Parse().placementCardMesh, "settings.placement-card-default");
        UnsetVar("TOURMALINE_RAYTRACED_SHADOWS");
        UnsetVar("TOURMALINE_CANOPY_FULL");
        Check(!tour::RunConfig::Parse().rayTracedSunShadows.has_value() &&
                  !tour::RunConfig::Parse().canopyFull.has_value(),
              "settings.island-defaults");
        SetVar("TOURMALINE_RAYTRACED_SHADOWS", "1");
        Check(tour::RunConfig::Parse().rayTracedSunShadows == true, "settings.rt-sun-on");
        SetVar("TOURMALINE_RAYTRACED_SHADOWS", "0");
        SetVar("TOURMALINE_CANOPY_FULL", "0");
        Check(tour::RunConfig::Parse().rayTracedSunShadows == false &&
                  tour::RunConfig::Parse().canopyFull == false,
              "settings.rt-off-local-canopy");
        UnsetVar("TOURMALINE_RAYTRACED_SHADOWS");
        UnsetVar("TOURMALINE_CANOPY_FULL");
        SetVar("TOURMALINE_PLACEMENT_MESH", "1");
        Check(tour::RunConfig::Parse().placementMesh, "settings.placement-mesh");
        SetVar("TOURMALINE_PLACEMENT_MESH", "0");
        Check(!tour::RunConfig::Parse().placementMesh, "settings.placement-mesh-opt-out");
        UnsetVar("TOURMALINE_PLACEMENT_MESH");
        Check(tour::RunConfig{}.placementMesh && tour::RunConfig::Parse().placementMesh,
              "settings.placement-mesh-default");
        using Mode = tour::PlacementFieldMode;
        for (const auto& [name, mode] : {std::pair{"baseline", Mode::Baseline},
                                         std::pair{"Schedule", Mode::Schedule},
                                         std::pair{"direct", Mode::DirectMask},
                                         std::pair{" combined ", Mode::Combined}}) {
            SetVar("TOURMALINE_PLACEMENT_FIELDS", name);
            Check(tour::RunConfig::Parse().placementFields == mode, "settings.placement-fields");
        }
        SetVar("TOURMALINE_PLACEMENT_FIELDS", "unknown");
        Check(!tour::RunConfig::Parse().placementFields, "settings.placement-fields-invalid");
        UnsetVar("TOURMALINE_PLACEMENT_FIELDS");
        Check(!tour::RunConfig::Parse().placementFields, "settings.placement-fields-opt-in");
        for (const char* bad : {"-1", "nan", "inf", "12m", "1e90"}) {
            SetVar("TOURMALINE_DETAIL_RADIUS", bad);
            Check(!tour::RunConfig::Parse().detailRadius, "settings.bad-radius");
        }
        UnsetVar("TOURMALINE_DETAIL_RADIUS");
    }
    // Loader layer filter is deterministic, retains caller filters, and leaves
    // unrelated layers (notably Khronos validation) enabled.
    {
        using namespace smvk::vulkan_layers;
        Check(kBlockedLayers.size() == 10, "vulkan-layer-filter.count");
        const std::string filter = BuildLoaderDisableFilter("~explicit~,VK_LAYER_custom");
        Check(filter.starts_with("~explicit~,VK_LAYER_custom,"),
              "vulkan-layer-filter.preserves-existing");
        for (const auto& layer : kBlockedLayers) {
            Check(filter.find(std::string(layer.name)) != std::string::npos,
                  "vulkan-layer-filter.blacklisted");
        }
        Check(filter.find("VK_LAYER_KHRONOS_validation") == std::string::npos,
              "vulkan-layer-filter.keeps-validation");
        Check(BuildLoaderDisableFilter(nullptr).starts_with("VK_LAYER_Twitch_Overlay"),
              "vulkan-layer-filter.empty");
    }

    // Helpers preserve historical semantics exactly.
    Check(tour::EnvBoolAtoi("1") && tour::EnvBoolAtoi("7") && !tour::EnvBoolAtoi("0") &&
              !tour::EnvBoolAtoi(nullptr),
          "runconfig.helper-bool-atoi");
    Check(tour::EnvExactZeroKill("0") && !tour::EnvExactZeroKill("off") &&
              !tour::EnvExactZeroKill(nullptr),
          "runconfig.helper-exact-zero");
    float x = 0, y = 0, z = 0;
    Check(tour::ParseVec3("1.5,-2.0,3.25", x, y, z) && x == 1.5f && y == -2.0f && z == 3.25f,
          "runconfig.helper-vec3");
    Check(!tour::ParseVec3("bogus", x, y, z), "runconfig.helper-vec3-reject");

    // Defaults with a clean slate for the touched vars.
    const char* kTouched[] = {"TOURMALINE_AA",
                              "TOURMALINE_LEAN",
                              "TOURMALINE_BENCH_OUTPUT",
                              "TOURMALINE_BENCH_HIDDEN",
                              "TOURMALINE_TEXVIEW_REPRO",
                              "TOURMALINE_STATS_HUD",
                              "TOURMALINE_MESH",
                              "TOURMALINE_CAPTURE",
                              "TOURMALINE_CAM_YAW",
                              "TOURMALINE_TERRAIN",
                              "TOURMALINE_TERRAIN_HFSHADOW",
                              "TOURMALINE_CANOPY_FOG",
                              "TOURMALINE_CANOPY_CPU_CULL",
                              "TOURMALINE_DOF",
                              "TOURMALINE_DOF_FOCUS",
                              "TOURMALINE_DOF_RANGE",
                              "TOURMALINE_DOF_RADIUS",
                              "TOURMALINE_LENS_FLARE",
                              "TOURMALINE_TERRAIN_RELIEF",
                              "TOURMALINE_TERRAIN_GRASS",
                              "TOURMALINE_TERRAIN_GRASS_ALPHA_SIZE",
                              "TOURMALINE_TERRAIN_WATER",
                              "TOURMALINE_WATER_MODEL",
                              "TOURMALINE_RIVER",
                              "TOURMALINE_TERRAIN_HFSHADOW_STEPS"};
    for (const char* n : kTouched)
        UnsetVar(n);
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(!c.aa.has_value(), "runconfig.default-aa-empty");
        Check(!c.meshSet && c.mesh, "runconfig.default-mesh-on");
        Check(c.capture < 0, "runconfig.default-capture-off");
        Check(!c.terrainPinned, "runconfig.default-terrain-unpinned");
        Check(!c.terrainWaterLevel, "terrain.water-default-dry");
        Check(c.terrainHfShadow == -1 && !c.terrainHfShadowSteps, "terrain.shadow-unpinned");
    }
    Check(!tour::RunConfig::Parse().leanStartup, "lean.default-off");
    SetVar("TOURMALINE_LEAN", "1");
    Check(tour::RunConfig::Parse().leanStartup, "lean.opt-in");
    SetVar("TOURMALINE_LEAN", "0");
    Check(!tour::RunConfig::Parse().leanStartup, "lean.zero");
    UnsetVar("TOURMALINE_LEAN");
    Check(tour::RunConfig::Parse().benchWidth == 0, "bench.default-output");
    SetVar("TOURMALINE_BENCH_OUTPUT", "3840x2160");
    const auto output = tour::RunConfig::Parse();
    Check(output.benchWidth == 3840 && output.benchHeight == 2160, "bench.4k-output");
    for (const char* bad : {"-1x720", "1280x0", "800x", "1920x1080p", "99999999999x1"}) {
        SetVar("TOURMALINE_BENCH_OUTPUT", bad);
        const auto invalid = tour::RunConfig::Parse();
        Check(invalid.benchWidth == 0 && invalid.benchHeight == 0, "bench.invalid-output");
    }
    UnsetVar("TOURMALINE_BENCH_OUTPUT");
    Check(!tour::RunConfig::Parse().benchHidden, "bench.visible-default");
    SetVar("TOURMALINE_BENCH_HIDDEN", "1");
    Check(tour::RunConfig::Parse().benchHidden, "bench.hidden-opt-in");
    SetVar("TOURMALINE_BENCH_HIDDEN", "0");
    Check(!tour::RunConfig::Parse().benchHidden, "bench.visible-zero");
    UnsetVar("TOURMALINE_BENCH_HIDDEN");
    using Replay = tour::TextureViewerReplay;
    using Action = Replay::Action;
    for (const char* invalid : {"-1", "8junk", "4294967296"}) {
        SetVar("TOURMALINE_TEXVIEW_REPRO", invalid);
        Check(!tour::RunConfig::Parse().textureViewerReplayFrame, "texture-replay.invalid");
    }
    const auto runReplay = [&](bool available, bool enabled) {
        Replay replay;
        replay.Arm(tour::RunConfig::Parse().textureViewerReplayFrame);
        int opens = 0, selections = 0, drops = 0, skips = 0;
        bool selected = false;
        for (unsigned frame = 0; frame < 30; ++frame) {
            auto action = replay.BeforePreview(frame);
            if (action == Action::Open) {
                ++opens;
                Check(frame == 1, "texture-replay.open");
            }
            if (action == Action::Select) {
                ++selections;
                Check(frame == 3 && opens == 1, "texture-replay.selection");
                selected = available;
            }
            const bool referenced = selected;
            action = replay.AfterPreview(frame, referenced);
            if (action == Action::Drop) {
                ++drops;
                Check(referenced && frame == 9, "texture-replay.drop-after-draw-at-eight");
                selected = false;
            }
            if (action == Action::Skip) {
                ++skips;
                Check(!referenced && frame == 9, "texture-replay.no-preview");
            }
        }
        Check(opens == int(enabled) && selections == int(enabled) &&
                  drops == int(enabled && available) && skips == int(enabled && !available),
              "texture-replay.once-per-viewer");
    };
    SetVar("TOURMALINE_TEXVIEW_REPRO", "1");
    runReplay(true, true);
    runReplay(true, true);
    runReplay(false, true);
    UnsetVar("TOURMALINE_TEXVIEW_REPRO");
    runReplay(true, false);
    Check(!tour::RunConfig::Parse().statsHud, "hud.default-off");
    SetVar("TOURMALINE_STATS_HUD", "1");
    Check(tour::RunConfig::Parse().statsHud, "hud.start-visible");
    SetVar("TOURMALINE_STATS_HUD", "0");
    Check(!tour::RunConfig::Parse().statsHud, "hud.start-hidden");
    UnsetVar("TOURMALINE_STATS_HUD");
    Check(tour::RunConfig::Parse().terrainRelief == 2, "terrain.relief-default");
    SetVar("TOURMALINE_TERRAIN_RELIEF", "3");
    Check(tour::RunConfig::Parse().terrainRelief == 3, "terrain.relief-opt-in");
    SetVar("TOURMALINE_TERRAIN_RELIEF", "-1");
    Check(tour::RunConfig::Parse().terrainRelief == 0, "terrain.relief-off");
    SetVar("TOURMALINE_TERRAIN_RELIEF", "1");
    Check(tour::RunConfig::Parse().terrainRelief == 1, "terrain.relief-normals");
    SetVar("TOURMALINE_TERRAIN_RELIEF", "2");
    Check(tour::RunConfig::Parse().terrainRelief == 2, "terrain.relief-pom");
    SetVar("TOURMALINE_TERRAIN_RELIEF", "99");
    Check(tour::RunConfig::Parse().terrainRelief == 3, "terrain.relief-max");
    UnsetVar("TOURMALINE_TERRAIN_RELIEF");
    SetVar("TOURMALINE_TERRAIN_SCATTER_MESH", "1");
    Check(tour::RunConfig::Parse().terrainScatterMesh, "terrain.scatter-mesh");
    SetVar("TOURMALINE_TERRAIN_SCATTER_MESH", "0");
    Check(!tour::RunConfig::Parse().terrainScatterMesh, "terrain.scatter-vertex");
    UnsetVar("TOURMALINE_TERRAIN_SCATTER_MESH");
    Check(tour::RunConfig::Parse().terrainScatterMesh, "terrain.scatter-mesh-default");
    Check(tour::RunConfig::Parse().terrainGrass, "terrain.grass-default");
    SetVar("TOURMALINE_TERRAIN_GRASS", "0");
    Check(!tour::RunConfig::Parse().terrainGrass, "terrain.grass-off");
    UnsetVar("TOURMALINE_TERRAIN_GRASS");
    Check(tour::RunConfig::Parse().terrainGrassAlphaSize == 0, "terrain.rgba-default");
    for (auto value : {"64", "128", "256", "512", "1024"}) {
        SetVar("TOURMALINE_TERRAIN_GRASS_ALPHA_SIZE", value);
        Check(tour::RunConfig::Parse().terrainGrassAlphaSize == uint32_t(std::atoi(value)),
              "terrain.compact-alpha");
    }
    for (auto value : {"0", "-1", "32", "130", "256oops", "2048"}) {
        SetVar("TOURMALINE_TERRAIN_GRASS_ALPHA_SIZE", value);
        Check(tour::RunConfig::Parse().terrainGrassAlphaSize == 0, "terrain.rgba-fallback");
    }
    UnsetVar("TOURMALINE_TERRAIN_GRASS_ALPHA_SIZE");
    UnsetVar("TOURMALINE_WATER_MODEL");
    UnsetVar("TOURMALINE_RIVER");
    Check(tour::RunConfig::Parse().water.plane == tour::WaterPlane::Auto, "water.auto");
    SetVar("TOURMALINE_WATER_MODEL", "lake");
    Check(tour::RunConfig::Parse().water.plane == tour::WaterPlane::Lake, "water.lake");
    SetVar("TOURMALINE_WATER_MODEL", "Ocean");
    Check(tour::RunConfig::Parse().water.plane == tour::WaterPlane::Ocean, "water.ocean");
    UnsetVar("TOURMALINE_WATER_MODEL");
    SetVar("TOURMALINE_RIVER", "0,12,0,4;10,11,0,6;10,10,8,2");
    auto water = tour::RunConfig::Parse().water;
    const auto river = water.Rivers();
    Check(river.size() == 2 && river[0].start.acrossZ == 2 &&
              river[0].end.acrossX == river[1].start.acrossX &&
              river[0].end.acrossZ == river[1].start.acrossZ && river[1].end.distance == 18 &&
              river[1].end.y == 10 && river[0].end.grade == river[1].start.grade &&
              river[0].end.grade == 2.f / 18.f && river[1].end.grade == 0.125f &&
              river[0].speed == 2.5f && river[1].foam == 1.f,
          "water.shared-bend-and-flow");
    for (const char* value : {"0,1,2,3",
                              "0,1,2,3;4,1,1,0",
                              "0,0,0,3;0,2,0,2",
                              "0,1,0,4;1,1,0,3;0,1,0,3",
                              "0,1,0,4;1,1,0,3;",
                              "0,nan,0,4;1,1,0,3"}) {
        SetVar("TOURMALINE_RIVER", value);
        Check(tour::RunConfig::Parse().water.Rivers().empty(), "water.invalid-river");
    }
    UnsetVar("TOURMALINE_RIVER");
    SetVar("TOURMALINE_TERRAIN_WATER", "0");
    Check(tour::RunConfig::Parse().terrainWaterLevel == 0.0f, "terrain.water-sea-level");
    SetVar("TOURMALINE_TERRAIN_WATER", " -12.75 ");
    Check(tour::RunConfig::Parse().terrainWaterLevel == -12.75f, "terrain.water-negative");
    for (const char* value : {"off", "NaN", "inf", "12m", "1e90"}) {
        SetVar("TOURMALINE_TERRAIN_WATER", value);
        Check(!tour::RunConfig::Parse().terrainWaterLevel, "terrain.water-off-or-invalid");
    }
    UnsetVar("TOURMALINE_TERRAIN_WATER");
    Check(tour::RunConfig::Parse().canopyFog, "terrain.canopy-default");
    Check(tour::RunConfig::Parse().canopyCpuCull, "canopy.cpu-cull-default");
    SetVar("TOURMALINE_CANOPY_CPU_CULL", "0");
    Check(!tour::RunConfig::Parse().canopyCpuCull, "canopy.cpu-cull-off");
    UnsetVar("TOURMALINE_CANOPY_CPU_CULL");
    SetVar("TOURMALINE_CANOPY_FOG", "0");
    SetVar("TOURMALINE_DOF", "1");
    SetVar("TOURMALINE_DOF_FOCUS", "26");
    SetVar("TOURMALINE_DOF_RANGE", "19");
    SetVar("TOURMALINE_DOF_RADIUS", "2.5");
    SetVar("TOURMALINE_LENS_FLARE", "0.75");
    {
        const auto c = tour::RunConfig::Parse();
        Check(!c.canopyFog && c.dof == true && c.dofFocus == 26.f && c.dofRange == 19.f &&
                  c.dofRadius == 2.5f && c.lensFlare == .75f,
              "optics.pins");
    }
    for (const char* n :
         {"CANOPY_FOG", "DOF", "DOF_FOCUS", "DOF_RANGE", "DOF_RADIUS", "LENS_FLARE"})
        UnsetVar((std::string("TOURMALINE_") + n).c_str());
    SetVar("TOURMALINE_TERRAIN_HFSHADOW", "off");
    Check(tour::RunConfig::Parse().terrainHfShadow == 0, "terrain.shadow-off");
    SetVar("TOURMALINE_TERRAIN_HFSHADOW", "near");
    Check(tour::RunConfig::Parse().terrainHfShadow == 1, "terrain.shadow-near");
    SetVar("TOURMALINE_TERRAIN_HFSHADOW", "full");
    SetVar("TOURMALINE_TERRAIN_HFSHADOW_STEPS", "64");
    {
        const auto c = tour::RunConfig::Parse();
        Check(c.terrainHfShadow == 2 && c.terrainHfShadowSteps == 64, "terrain.shadow-full");
    }
    SetVar("TOURMALINE_TERRAIN_HFSHADOW_STEPS", "65");
    Check(!tour::RunConfig::Parse().terrainHfShadowSteps, "terrain.shadow-budget-limit");
    UnsetVar("TOURMALINE_TERRAIN_HFSHADOW");
    UnsetVar("TOURMALINE_TERRAIN_HFSHADOW_STEPS");

    SetVar("TOURMALINE_CONTENT_DIR", "shared folder");
    Check(tour::RunConfig::Parse().contentDir == "shared folder", "runconfig.content-directory");
    UnsetVar("TOURMALINE_CONTENT_DIR");

    // The gameplay seed is a strict unsigned 64-bit decimal, including zero.
    UnsetVar("TOURMALINE_RNG_SEED");
    Check(!tour::RunConfig::Parse().rngSeed.has_value(), "runconfig.default-rng-seed-unset");
    SetVar("TOURMALINE_RNG_SEED", "0");
    Check(tour::RunConfig::Parse().rngSeed == 0, "runconfig.rng-zero-valid");
    SetVar("TOURMALINE_RNG_SEED", "18446744073709551615");
    Check(tour::RunConfig::Parse().rngSeed == UINT64_MAX, "runconfig.rng-max-uint64-valid");
    for (const char* invalid : {"18446744073709551616", "-1", "12oops", ""}) {
        SetVar("TOURMALINE_RNG_SEED", invalid);
        Check(!tour::RunConfig::Parse().rngSeed.has_value(), "runconfig.rng-invalid-rejected");
    }
    UnsetVar("TOURMALINE_RNG_SEED");

    UnsetVar("TOURMALINE_GI_CLAY_EV");
    Check(!tour::RunConfig::Parse().giClayEv, "runconfig.clay-default-no-override");
    SetVar("TOURMALINE_GI_CLAY_EV", "-6");
    Check(tour::RunConfig::Parse().giClayEv == -6.f, "runconfig.clay-lower-bound");
    SetVar("TOURMALINE_GI_CLAY_EV", "0");
    Check(tour::RunConfig::Parse().giClayEv == 0.f, "runconfig.clay-same-exposure");
    SetVar("TOURMALINE_GI_CLAY_EV", "12");
    Check(tour::RunConfig::Parse().giClayEv == 12.f, "runconfig.clay-upper-bound");
    for (const char* invalid : {"-6.1", "12.1", "1ev", "nan", "inf"}) {
        SetVar("TOURMALINE_GI_CLAY_EV", invalid);
        Check(!tour::RunConfig::Parse().giClayEv, "runconfig.clay-invalid-rejected");
    }
    UnsetVar("TOURMALINE_GI_CLAY_EV");

    // Validated pin parsing (authored scene wins invalid values).
    SetVar("TOURMALINE_AA", "msaa2xcustom");
    {
        const tour::RunConfig c = tour::RunConfig::Parse();
        Check(c.aa.has_value() && *c.aa == tour::AaPin::Msaa2xCustom, "runconfig.parse-aa-custom");
    }
    SetVar("TOURMALINE_AA", "msaa2x");
    SetVar("TOURMALINE_MESH", "0");
    SetVar("TOURMALINE_CAPTURE", "48");
    SetVar("TOURMALINE_CAM_YAW", "90.0");
    SetVar("TOURMALINE_FOV", "70.0");
    SetVar("TOURMALINE_TERRAIN", "1");
    SetVar("TOURMALINE_SSR", "off");
    SetVar("TOURMALINE_AO", "ssao");
    SetVar("TOURMALINE_VOLUMETRIC", "1");
    SetVar("TOURMALINE_VOLUMETRIC_STEPS", "64");
    SetVar("TOURMALINE_BLOOM_THRESHOLD", "400");
    SetVar("TOURMALINE_BLOOM_FFT", "1");
    SetVar("TOURMALINE_AUTO_EXPOSURE", "0");
    SetVar("TOURMALINE_CUBEMAP", "0");
    SetVar("TOURMALINE_SH9", "1");
    SetVar("TOURMALINE_CONTACT_SHADOWS", "0");
    SetVar("TOURMALINE_CONTACT_SHADOWS_STEPS", "24");
    SetVar("TOURMALINE_CONTACT_SHADOWS_RES", "1");
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(c.aa.has_value() && *c.aa == tour::AaPin::Msaa2x, "runconfig.parse-aa");
        Check(c.meshSet && !c.mesh && c.meshDeviceKilled, "runconfig.parse-mesh-kill");
        Check(c.capture == 48, "runconfig.parse-capture");
        Check(c.camYawDeg.has_value() && *c.camYawDeg == 90.0f, "runconfig.parse-yaw");
        Check(c.camFovDeg.has_value() && *c.camFovDeg == 70.0f, "runconfig.parse-fov");
        Check(c.terrainPinned && c.terrain, "runconfig.parse-terrain");
        Check(c.ssr.has_value() && *c.ssr == tour::OnOffPin::Off, "runconfig.parse-ssr-pin");
        Check(c.ao.has_value() && *c.ao == tour::AoPin::Ssao, "runconfig.parse-ao-pin");
        Check(c.volumetric.has_value() && *c.volumetric == tour::OnOffPin::On,
              "runconfig.parse-vol-pin");
        Check(c.volumetricSteps.has_value() && *c.volumetricSteps == 64,
              "runconfig.parse-vol-steps");
        Check(c.bloomThreshold.has_value() && *c.bloomThreshold == 400.0f,
              "runconfig.parse-bloom-thr");
        Check(c.bloomFft.has_value() && *c.bloomFft == tour::OnOffPin::On,
              "runconfig.parse-bloom-fft");
        Check(c.autoExposure.has_value() && !*c.autoExposure, "runconfig.parse-autoexp-pin");
        Check(c.cubemap.has_value() && !*c.cubemap, "runconfig.parse-cubemap-kill");
        Check(c.diffuseProbes.value_or(false), "runconfig.sh9-independent-of-reflections");
        Check(c.contactShadows.has_value() && *c.contactShadows == tour::OnOffPin::Off,
              "runconfig.parse-contact-pin");
        Check(c.contactShadowSteps.has_value() && *c.contactShadowSteps == 24,
              "runconfig.parse-contact-steps");
        Check(c.contactShadowRes.has_value() && *c.contactShadowRes == 1,
              "runconfig.parse-contact-res");
    }
    for (const char* n : kTouched)
        UnsetVar(n);
    UnsetVar("TOURMALINE_SSR");
    UnsetVar("TOURMALINE_AO");
    UnsetVar("TOURMALINE_VOLUMETRIC");
    UnsetVar("TOURMALINE_VOLUMETRIC_STEPS");
    UnsetVar("TOURMALINE_BLOOM_THRESHOLD");
    UnsetVar("TOURMALINE_AUTO_EXPOSURE");
    UnsetVar("TOURMALINE_CUBEMAP");
    UnsetVar("TOURMALINE_SH9");

    UnsetVar("TOURMALINE_SHADOW_CPU_CASCADE_LEAVES");
    Check(!tour::RunConfig::Parse().shadowCpuCascadeLeaves, "runconfig.shadow-auto");
    {
        tour::RunConfig native{};
        Check(!native.WantsStreamline(true) && native.WantsStreamline(false),
              "runconfig.native-benchmark-and-interactive-toggle");
        native.dlss = "quality";
        Check(native.WantsStreamline(true), "runconfig.bench-explicit-dlss");
        native.dlss = "off";
        Check(!native.WantsStreamline(false), "runconfig.native-explicit-off");
    }
    SetVar("TOURMALINE_SHADOW_CPU_CASCADE_LEAVES", "1");
    Check(tour::RunConfig::Parse().shadowCpuCascadeLeaves == tour::OnOffPin::On,
          "runconfig.shadow-force-per-cascade");
    SetVar("TOURMALINE_SHADOW_CPU_CASCADE_LEAVES", "0");
    Check(tour::RunConfig::Parse().shadowCpuCascadeLeaves == tour::OnOffPin::Off,
          "runconfig.shadow-legacy-shared");
    UnsetVar("TOURMALINE_SHADOW_CPU_CASCADE_LEAVES");

    for (const char* invalid : {"0", "-2", "nan", "inf", "2px"}) {
        SetVar("TOURMALINE_RAY_SUN_DISTANCE", invalid);
        Check(tour::RunConfig::Parse().raySunDistance == 0.f, "runconfig.rt-sun-invalid");
    }
    SetVar("TOURMALINE_RAY_SUN_DISTANCE", " 12 ");
    Check(tour::RunConfig::Parse().raySunDistance == 12.f, "runconfig.rt-sun-direct-range");
    SetVar("TOURMALINE_RAY_SUN_DISTANCE", "3000");
    Check(tour::RunConfig::Parse().raySunDistance == 2000.f, "runconfig.rt-sun-upper-limit");
    UnsetVar("TOURMALINE_RAY_SUN_DISTANCE");
    SetVar("TOURMALINE_RAY_HULLS", "1");
    Check(tour::RunConfig::Parse().rayHulls, "runconfig.rt-offline-hulls");
    UnsetVar("TOURMALINE_RAY_HULLS");
    Check(!tour::RunConfig::Parse().rayHulls, "runconfig.rt-offline-hulls-default");
    UnsetVar("TOURMALINE_SHADOW_MIN_CASTER_TEXELS");
    Check(tour::RunConfig::Parse().shadowMinCasterTexels == 0.0f, "runconfig.caster-default");
    UnsetVar("TOURMALINE_SHADOW_RECEIVER_CULL");
    UnsetVar("TOURMALINE_SHADOW_FAR_LOD_SCALE");
    Check(tour::RunConfig::Parse().shadowReceiverCull &&
              tour::RunConfig::Parse().shadowFarLodScale == 1.0f,
          "runconfig.receiver-default");
    SetVar("TOURMALINE_SHADOW_RECEIVER_CULL", "0");
    SetVar("TOURMALINE_SHADOW_FAR_LOD_SCALE", " 4 ");
    Check(!tour::RunConfig::Parse().shadowReceiverCull &&
              tour::RunConfig::Parse().shadowFarLodScale == 4.0f,
          "runconfig.receiver-pins");
    for (const char* invalid : {"0", "-2", "0.5", "nan", "inf", "2px"}) {
        SetVar("TOURMALINE_SHADOW_FAR_LOD_SCALE", invalid);
        Check(tour::RunConfig::Parse().shadowFarLodScale == 1.0f, "runconfig.far-lod-invalid");
    }
    UnsetVar("TOURMALINE_SHADOW_RECEIVER_CULL");
    UnsetVar("TOURMALINE_SHADOW_FAR_LOD_SCALE");
    SetVar("TOURMALINE_SHADOW_MIN_CASTER_TEXELS", " 2.5 ");
    Check(tour::RunConfig::Parse().shadowMinCasterTexels == 2.5f, "runconfig.caster-diameter");
    for (const char* invalid : {"-1", "nan", "inf", "2px"}) {
        SetVar("TOURMALINE_SHADOW_MIN_CASTER_TEXELS", invalid);
        Check(tour::RunConfig::Parse().shadowMinCasterTexels == 0.0f, "runconfig.caster-invalid");
    }
    UnsetVar("TOURMALINE_SHADOW_MIN_CASTER_TEXELS");

    UnsetVar("TOURMALINE_GPU_SCENE_MIN_PIXELS");
    Check(tour::RunConfig::Parse().gpuSceneMinPixels == 0.0f, "runconfig.detail-default");
    SetVar("TOURMALINE_GPU_SCENE_MIN_PIXELS", "4");
    const auto detail = tour::RunConfig::Parse();
    Check(detail.gpuSceneMinPixels == 4.0f && detail.shadowMinCasterTexels == 0.0f,
          "runconfig.detail-independent");
    UnsetVar("TOURMALINE_GPU_SCENE_MIN_PIXELS");

    // Local contact shadows are independent of the sun and opt-in.
    UnsetVar("TOURMALINE_LOCAL_CONTACT_SHADOWS");
    Check(!tour::RunConfig::Parse().localContactShadows.has_value(),
          "runconfig.default-local-contact-unset");
    SetVar("TOURMALINE_CONTACT_SHADOWS", "0");
    SetVar("TOURMALINE_LOCAL_CONTACT_SHADOWS", "on");
    {
        const auto c = tour::RunConfig::Parse();
        Check(c.localContactShadows == tour::OnOffPin::On &&
                  c.contactShadows == tour::OnOffPin::Off,
              "runconfig.local-contact-independent-of-sun");
    }
    SetVar("TOURMALINE_LOCAL_CONTACT_SHADOWS", "0");
    Check(tour::RunConfig::Parse().localContactShadows == tour::OnOffPin::Off,
          "runconfig.local-contact-off");
    SetVar("TOURMALINE_LOCAL_CONTACT_SHADOWS", "maybe");
    Check(!tour::RunConfig::Parse().localContactShadows.has_value(),
          "runconfig.invalid-local-contact-unset");
    UnsetVar("TOURMALINE_LOCAL_CONTACT_SHADOWS");
    UnsetVar("TOURMALINE_CONTACT_SHADOWS");

    // Contact-shadow pins: bad/out-of-range values warn and leave the
    // authored scene winning (RES only takes 1 full | 2 half).
    SetVar("TOURMALINE_CONTACT_SHADOWS", "maybe");
    SetVar("TOURMALINE_CONTACT_SHADOWS_STEPS", "99");
    SetVar("TOURMALINE_CONTACT_SHADOWS_DIST", "0.001");
    SetVar("TOURMALINE_CONTACT_SHADOWS_THICKNESS", "5.0");
    SetVar("TOURMALINE_CONTACT_SHADOWS_RES", "3");
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(!c.contactShadows.has_value(), "runconfig.invalid-contact-unset");
        Check(!c.contactShadowSteps.has_value(), "runconfig.invalid-contact-steps-unset");
        Check(!c.contactShadowDist.has_value(), "runconfig.invalid-contact-dist-unset");
        Check(!c.contactShadowThickness.has_value(), "runconfig.invalid-contact-thickness-unset");
        Check(!c.contactShadowRes.has_value(), "runconfig.invalid-contact-res-unset");
    }
    UnsetVar("TOURMALINE_CONTACT_SHADOWS");
    UnsetVar("TOURMALINE_CONTACT_SHADOWS_STEPS");
    UnsetVar("TOURMALINE_CONTACT_SHADOWS_DIST");
    UnsetVar("TOURMALINE_CONTACT_SHADOWS_THICKNESS");
    UnsetVar("TOURMALINE_CONTACT_SHADOWS_RES");

    // Geometry-streaming pin: parse + log plumbing only (the serializer
    // reads the env directly - see the field's note).
    SetVar("TOURMALINE_GEOMETRY_STREAMING", "on");
    SetVar("TOURMALINE_GEOMETRY_BUDGET_MB", "8");
    SetVar("TOURMALINE_GEOMETRY_EVICT_IDLE", "16");
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(c.geometryStreaming.has_value() && *c.geometryStreaming == tour::OnOffPin::On,
              "runconfig.parse-geo-streaming");
        Check(c.geometryBudgetMb.has_value() && *c.geometryBudgetMb == 8,
              "runconfig.parse-geo-budget");
        Check(c.geometryEvictIdle.has_value() && *c.geometryEvictIdle == 16,
              "runconfig.parse-geo-evict-idle");
    }
    SetVar("TOURMALINE_GEOMETRY_STREAMING", "maybe");
    SetVar("TOURMALINE_GEOMETRY_BUDGET_MB", "0");
    SetVar("TOURMALINE_GEOMETRY_EVICT_IDLE", "-4");
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(!c.geometryStreaming.has_value(), "runconfig.invalid-geo-streaming-unset");
        Check(!c.geometryBudgetMb.has_value(), "runconfig.invalid-geo-budget-unset");
        Check(!c.geometryEvictIdle.has_value(), "runconfig.invalid-geo-evict-idle-unset");
    }
    UnsetVar("TOURMALINE_GEOMETRY_STREAMING");
    UnsetVar("TOURMALINE_GEOMETRY_BUDGET_MB");
    UnsetVar("TOURMALINE_GEOMETRY_EVICT_IDLE");

    for (const char* invalid :
         {"0", "4097", "8192", "oops", "42mb", "1.5", "-4", "9999999999999999999999"}) {
        SetVar("TOURMALINE_GEOMETRY_BUDGET_MB", invalid);
        Check(!tour::RunConfig::Parse().geometryBudgetMb, "runconfig.geometry.invalid-or-partial");
    }
    for (const unsigned valid : {1u, 4096u}) {
        SetVar("TOURMALINE_GEOMETRY_BUDGET_MB", std::to_string(valid).c_str());
        Check(tour::RunConfig::Parse().geometryBudgetMb == valid, "runconfig.geometry.boundary");
    }
    UnsetVar("TOURMALINE_GEOMETRY_BUDGET_MB");
    Check(!tour::RunConfig::Parse().geometryBudgetMb, "runconfig.geometry.automatic");

    SetVar("TOURMALINE_GEOMETRY_BUDGET_MB", "1");
    SetVar("TOURMALINE_GEOMETRY_EVICT_IDLE", "9frames");
    SetVar("TOURMALINE_COARSE_ONLY", "0");
    {
        auto run = tour::RunConfig::Parse();
        Check(run.Geometry().PromotionBytes(1536ull << 20) == (1ull << 20) &&
                  !run.geometryEvictIdle && run.coarseOnly,
              "runconfig.geometry.environment");
        run.geometryArenaMb = 6144;
        Check(run.Geometry().source == tour::GeometryBudget::Source::CommandLine &&
                  run.Geometry().mib == 6144 &&
                  run.Geometry().PromotionBytes(6144ull << 20) == (2048ull << 20),
              "runconfig.geometry.cli-precedes-environment");
    }
    UnsetVar("TOURMALINE_GEOMETRY_BUDGET_MB");
    UnsetVar("TOURMALINE_GEOMETRY_EVICT_IDLE");
    UnsetVar("TOURMALINE_COARSE_ONLY");

    // Gfx temporal seed-split kill pin: exact "0" kills (the disocclusion
    // diagnostic), anything else keeps the split (histories default on).
    SetVar("TOURMALINE_GFX_SEED_HISTORY", "0");
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(c.seedHistoryKilled, "runconfig.parse-seed-history-kill");
    }
    SetVar("TOURMALINE_GFX_SEED_HISTORY", "1");
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(!c.seedHistoryKilled, "runconfig.parse-seed-history-on");
    }
    UnsetVar("TOURMALINE_GFX_SEED_HISTORY");
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(!c.seedHistoryKilled, "runconfig.parse-seed-history-default-on");
    }

    // Invalid pins warn (stderr) and leave the authored scene winning.
    SetVar("TOURMALINE_AA", "bogus");
    SetVar("TOURMALINE_SSR", "maybe");
    SetVar("TOURMALINE_AO", "xx");
    SetVar("TOURMALINE_VOLUMETRIC_STEPS", "7"); // below range... valid? 7 in 4..128!
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(!c.aa.has_value(), "runconfig.invalid-aa-unset");
        Check(!c.ssr.has_value(), "runconfig.invalid-ssr-unset");
        Check(!c.ao.has_value(), "runconfig.invalid-ao-unset");
        Check(c.volumetricSteps.has_value() && *c.volumetricSteps == 7,
              "runconfig.inrange-steps-set");
    }
    UnsetVar("TOURMALINE_AA");
    UnsetVar("TOURMALINE_SSR");
    UnsetVar("TOURMALINE_AO");
    SetVar("TOURMALINE_VOLUMETRIC_STEPS", "2"); // below 4: rejected
    SetVar("TOURMALINE_BLOOM_INTENSITY", "99"); // above 4: rejected
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(!c.volumetricSteps.has_value(), "runconfig.oorange-steps-unset");
        Check(!c.bloomIntensity.has_value(), "runconfig.oorange-bloom-unset");
    }
    UnsetVar("TOURMALINE_VOLUMETRIC_STEPS");
    UnsetVar("TOURMALINE_BLOOM_INTENSITY");
    // Legacy AA spellings still accepted (both call sites unified).
    SetVar("TOURMALINE_AA", "t2x");
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(c.aa.has_value() && *c.aa == tour::AaPin::SmaaT2x, "runconfig.parse-aa-legacy-t2x");
    }
    UnsetVar("TOURMALINE_AA");

    // Log + unknown-var warn never crash (output goes to stderr).
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        c.Log();
        tour::RunConfig::WarnUnknown();
        Check(true, "runconfig.log-no-crash");
    }

    // ---- The three pin re-application regressions (the review batch) ----
    // (1) TOURMALINE_AMBIENT with trailing whitespace: the Parse snapshot
    // must TRIM so the re-application path (ApplyHeadlessPostfxOverrides,
    // which reads c.ambient/c.gi verbatim) sees the same value the startup
    // getenv site trims — "baked " must parse IDENTICALLY on both paths.
    SetVar("TOURMALINE_AMBIENT", "baked ");
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(c.ambient.has_value() && *c.ambient == "baked",
              "runconfig.ambient-trimmed (re-application parity)");
    }
    SetVar("TOURMALINE_AMBIENT", " baked");
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(c.ambient.has_value() && *c.ambient == "baked", "runconfig.ambient-trimmed-lead");
    }
    UnsetVar("TOURMALINE_AMBIENT");

    // (2) TOURMALINE_GI_VOLUMES=0 sets the kill pin (the re-application
    // path must re-apply it AFTER the render-settings seed — an authored
    // scene with volumes enabled must never silently re-enable them).
    SetVar("TOURMALINE_GI_VOLUMES", "0");
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(c.giVolumesKilled, "runconfig.gi-volumes-kill-pin");
    }
    SetVar("TOURMALINE_GI_VOLUMES", "1");
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(!c.giVolumesKilled, "runconfig.gi-volumes-kill-pin-off");
    }
    UnsetVar("TOURMALINE_GI_VOLUMES");

    // (3) TOURMALINE_GI=0 with TOURMALINE_AMBIENT=off: a valid no-op pair
    // (the legacy pin sees an already-non-baked mode and keeps it). The
    // Parse snapshot stores both; the re-application path's
    // LegacyGiAmbientPin must return the CURRENT mode (not nullopt) for a
    // valid no-op — the false "unknown value" warning was the bug.
    SetVar("TOURMALINE_AMBIENT", "off");
    SetVar("TOURMALINE_GI", "0");
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(c.ambient.has_value() && *c.ambient == "off", "runconfig.gi-noop-pair-ambient");
        Check(c.gi.has_value() && *c.gi == "0", "runconfig.gi-noop-pair-gi");
    }
    UnsetVar("TOURMALINE_AMBIENT");
    UnsetVar("TOURMALINE_GI");

    // (4) JHFAA-style shading-normal validity correction pins: default
    // unset (experimental, OFF), valid on/off parse, invalid warns and
    // stays unset. The debug overlay pin parses independently of the
    // correction pin (the overlay must work with the correction off).
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(!c.normalFix.has_value(), "runconfig.default-normal-fix-unset");
        Check(!c.normalFixDebug.has_value(), "runconfig.default-normal-fix-debug-unset");
    }
    SetVar("TOURMALINE_NORMAL_FIX", "1");
    SetVar("TOURMALINE_NORMAL_FIX_DEBUG", "on");
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(c.normalFix.has_value() && *c.normalFix == tour::OnOffPin::On,
              "runconfig.parse-normal-fix-on");
        Check(c.normalFixDebug.has_value() && *c.normalFixDebug == tour::OnOffPin::On,
              "runconfig.parse-normal-fix-debug-on");
    }
    SetVar("TOURMALINE_NORMAL_FIX", "maybe");
    SetVar("TOURMALINE_NORMAL_FIX_DEBUG", "0");
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(!c.normalFix.has_value(), "runconfig.invalid-normal-fix-unset");
        Check(c.normalFixDebug.has_value() && *c.normalFixDebug == tour::OnOffPin::Off,
              "runconfig.parse-normal-fix-debug-off");
    }
    UnsetVar("TOURMALINE_NORMAL_FIX");
    UnsetVar("TOURMALINE_NORMAL_FIX_DEBUG");

    // (5) Texture-streaming mip bias (the resolution-scaling study's
    // asset-quality pin): default 0, valid float parse, out-of-range
    // warns and falls back to 0 (the demand stays un-biased).
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(c.texstreamMipBias == 0.0f, "runconfig.default-texstream-mip-bias-zero");
    }
    SetVar("TOURMALINE_TEXSTREAM_MIP_BIAS", "0.585");
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(std::abs(c.texstreamMipBias - 0.585f) < 1e-4f, "runconfig.parse-texstream-mip-bias");
    }
    SetVar("TOURMALINE_TEXSTREAM_MIP_BIAS", "42");
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(c.texstreamMipBias == 0.0f, "runconfig.invalid-texstream-mip-bias-falls-back");
    }
    UnsetVar("TOURMALINE_TEXSTREAM_MIP_BIAS");

    for (int mask = 0; mask < 4; ++mask) {
        SetVar("TOURMALINE_GPU_SCENE_VISIBILITY", mask & 1 ? "1" : "0");
        SetVar("TOURMALINE_GPU_SCENE_VISIBILITY_PROD", mask & 2 ? "1" : "0");
        const auto cfg = tour::RunConfig::Parse();
        Check(cfg.gpuSceneVisibility == (mask != 0), "visibility.prod-implies-classification");
        Check(cfg.gpuSceneVisibilityProd == bool(mask & 2), "visibility.prod-opt-in");
    }
    UnsetVar("TOURMALINE_GPU_SCENE_VISIBILITY");
    UnsetVar("TOURMALINE_GPU_SCENE_VISIBILITY_PROD");

    // A/B glass and decal captures use the same visibility switch as the inspector.
    {
        constexpr auto key = "TOURMALINE_BLENDED_GEOMETRY";
        const char* old = std::getenv(key);
        const std::string saved = old ? old : "";
        UnsetVar(key);
        Check(tour::RunConfig::Parse().blendedGeometry, "blend.default-visible");
        SetVar(key, "off");
        Check(!tour::RunConfig::Parse().blendedGeometry, "blend.hide");
        SetVar(key, "1");
        Check(tour::RunConfig::Parse().blendedGeometry, "blend.show");
        SetVar(key, "bad");
        Check(tour::RunConfig::Parse().blendedGeometry, "blend.bad-keeps-visible");
        if (saved.empty())
            UnsetVar(key);
        else
            SetVar(key, saved.c_str());
    }

    // (6) GPU-cull baseline dump frame (TOURMALINE_CULL_DUMP): default
    // off (-1), a valid frame parses, and a frame below 2 warns and
    // stays off (the verdict readback accepts one flight of staleness —
    // frame 1 would read a buffer the cull chain has not seeded twice).
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(c.cullDump == -1, "runconfig.default-cull-dump-off");
    }
    SetVar("TOURMALINE_CULL_DUMP", "12");
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(c.cullDump == 12, "runconfig.parse-cull-dump");
    }
    SetVar("TOURMALINE_CULL_DUMP", "1");
    {
        tour::RunConfig c = tour::RunConfig::Parse();
        Check(c.cullDump == -1, "runconfig.invalid-cull-dump-falls-back");
    }
    UnsetVar("TOURMALINE_CULL_DUMP");

    std::cout << "checks=" << g_checks << " failures=" << g_failures << "\n";
    return g_failures == 0 ? 0 : 1;
}
