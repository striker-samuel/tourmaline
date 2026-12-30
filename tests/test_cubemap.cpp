// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// cubemap_tests: CPU-side regression tests for cubemap support.
// No GPU required:
//  - FaceUvToDirection face layout (Engine/Renderer/cubemap.h, shared with
//    the CubemapBaker): face centers must map to the face axes and every
//    texel direction must be non-degenerate + dominated by its face axis
//    (what TextureCube face selection expects).
//  - GenerateCubemapFacePixels sizes per face.
//  - CubemapVfsPath naming.
//  - RHI helpers: IsCubemapLayerCount + MakeCubemapCreateInfo (smvk.h).

#include <cmath>
#include <iostream>

#include <Engine/GI/probe_census.h>
#include <Engine/GI/triangle_bvh.h>
#include <Engine/Renderer/cubemap.h>
#include <Engine/Renderer/cubemap_face_demand.h>
#include <Engine/Renderer/cubemap_placement.h>
#include <Engine/Renderer/cubemap_prefilter.h>
#include <Engine/Rendergraph/forwardplus.h>
#include <Engine/Rendergraph/probepremix.h>
#include <Engine/WorldPartition/CubemapChannel.h>
#include <Engine/WorldPartition/DiffuseProbeGrid.h>
#include <memory>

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

void TestProbeCensus() {
    using namespace tour::gi;
    ProbeCensus level, live;
    smvk::CubemapManifestEntry row{};
    row.solar = true;
    row.diffuse.resize(SolarKeyCount);
    level.Capture(row, [](uint8_t key) { return key != 8; });
    Check(level.sites.diffuse == 1 && level.sites.reflections == 1 && level.solar[8].diffuse == 1 &&
              level.solar[8].reflections == 0 && level.missingTextures == 1,
          "census.one-site-multiple-keys");
    row.diffuseOnly = true;
    level.Capture(row, [](uint8_t) { return true; });
    Check(level.sites.diffuse == 2 && level.sites.reflections == 1 && level.solar[4].diffuse == 2 &&
              level.solar[4].reflections == 1,
          "census.diffuse-only");
    live.Resident(true, false, {7, 8, .25f}, true, true);
    live.Resident(true, false, {4, 4, 0}, true, false);
    Check(live.sites.reflections == 2 && live.solar[7].reflections == 1 &&
              live.solar[8].reflections == 1 && live.solar[4].reflections == 1 &&
              live.solar[0].reflections == 0,
          "census.actual-resident-keys");
    live.Resident(false, true, {0, 1, .2f}, true, true);
    live.Resident(false, false, {}, true, false);
    Check(live.fixed.reflections == 1 && live.day.reflections == 1 && live.night.reflections == 1 &&
              live.solar[1].reflections == 0,
          "census.separate-legacy-pairs");
    level.Page(true, 512);
    level.Page(false, 512);
    Check(level.sites.ddgi == 1024 && level.fixed.ddgi == 512 &&
              std::all_of(level.solar.begin(),
                          level.solar.end(),
                          [](const auto& k) { return k.ddgi == 512; }),
          "census.ddgi-counts-sites-once");
}

void TestSolarDiffuseProbes() {
    using namespace tour::gi;
    Check(SolarPair({}).a == 0 && SolarPair({}).b == 0, "solar.off-preserves-authored");
    bool roundTrip = true;
    for (uint8_t i = 2; i < SolarKeyCount; ++i) {
        auto sun = BakeSun(i);
        auto p = SolarPair(sun);
        roundTrip &=
            sun.active && ((p.a == i && p.weight < 0.0001f) || (p.b == i && p.weight > 0.9999f));
    }
    Check(roundTrip, "solar.keys-roundtrip-both-directions");
    auto light = BakeSun(3);
    light.sun.elevation = 7.5f;
    const auto rising = SolarPair(light);
    light.sun.azimuth = 270;
    const auto setting = SolarPair(light);
    Check(rising.a == 3 && rising.b == 4 && setting.a == 9 && setting.b == 8 &&
              std::abs(rising.weight - .5f) < 1e-5f && rising.weight == setting.weight,
          "solar.separate-azimuths-same-elevation");
    // Deliberately dissimilar synthetic east/west irradiances expose an
    // instantaneous swap even when the elevation interpolation is correct.
    auto solarSample = [](float azimuth, float elevation, bool physical) {
        tour::daynight::Lighting l{};
        l.active = true;
        l.sun = {azimuth, elevation};
        const auto p = SolarPair(l);
        const auto bits = PackDdgiKeys(p, l, physical);
        const auto endpoint = [](unsigned k) { return k >= 3 && k <= 9 ? 12u - k : k; };
        const auto mix = [](float a, float b, float t) { return a + (b - a) * t; };
        const unsigned a = bits & 255u, b = (bits >> 8) & 255u;
        return mix(mix(a, b, p.weight),
                   mix(endpoint(a), endpoint(b), p.weight),
                   float(bits >> 16) / 65536.f);
    };
    for (float h : {1.f, 3.f, 7.5f, 12.f, 32.f, 50.f, 75.f}) {
        Check(std::abs(solarSample(179.999f, h, true) - solarSample(180.001f, h, true)) < .001f,
              "ddgi.physical-south-continuity");
        Check(std::abs(solarSample(359.999f, h, true) - solarSample(.001f, h, true)) < .001f,
              "ddgi.physical-north-continuity");
    }
    Check(solarSample(180.f, 12.f, true) == 6.f && solarSample(180.f, 12.f, false) == 4.f &&
              solarSample(270.f, 12.f, true) == 8.f && PackDdgiKeys({}, light, true) == 0,
          "ddgi.half-at-meridian-preserve-artistic-away-and-authored");
    light.sun.elevation = -15;
    Check(SolarPair(light).a == 1 && SolarPair(light).weight == 0, "solar.night-clamp");

    DiffuseProjection projection;
    constexpr int n = 32;
    for (int f = 0; f < 6; f++)
        for (int y = 0; y < n; y++)
            for (int x = 0; x < n; x++) {
                auto d =
                    smvk::FaceUvToDirection(smvk::CubemapFace(f), (x + .5f) / n, (y + .5f) / n);
                glm::vec3 v(d.x, d.y, d.z);
                float inv = 1.f / glm::length(v);
                v *= inv;
                projection.Add(v, {1, 1 + v.y, 1 + v.z * v.z}, inv * inv * inv);
            }
    auto sh = projection.Finish();
    const auto up = EvaluateSH9(sh, {0, 1, 0});
    const auto bottom = EvaluateSH9(sh, {0, -1, 0});
    const auto z = EvaluateSH9(sh, {0, 0, 1});
    Check(glm::length(up - glm::vec3(1, 5.f / 3, 1.25f)) < .001f &&
              glm::length(bottom - glm::vec3(1, 1.f / 3, 1.25f)) < .001f &&
              glm::length(z - glm::vec3(1, 1, 1.5f)) < .001f,
          "sh9.constant-linear-quadratic-lambert");

    smvk::CubemapManifestEntry e{};
    e.vfsPath = "gi/test.ktx2";
    e.hasNight = e.solar = e.diffuseOnly = true;
    e.influenceRadius = 1;
    e.fadeRadius = 0;
    e.DeriveSymmetricBox();
    e.diffuse.resize(e.KeyCount());
    for (size_t i = 0; i < e.diffuse.size(); i++)
        e.diffuse[i][0] = glm::vec3(float(i));
    std::string err;
    std::vector<smvk::CubemapManifestEntry> rows;
    auto manifest = smvk::CubemapManifestSerialize({e});
    Check(smvk::CubemapManifestParse(manifest, rows, err) && rows.size() == 1 &&
              rows[0].diffuseOnly && rows[0].solar && rows[0].diffuse == e.diffuse &&
              rows[0].KeyPath(9) == "gi/test_sun9.ktx2" &&
              rows[0].KeyPath(1) == rows[0].NightPath(),
          "sh9.solar-manifest");
    Check(!smvk::CubemapManifestParse(manifest.substr(0, manifest.size() - 3), rows, err) &&
              !smvk::CubemapManifestParse("a.ktx2 0 0 0 1 1 only", rows, err) &&
              !smvk::CubemapManifestParse("a.ktx2 0 0 0 1 1 solar1", rows, err),
          "sh9.reject-missing-keys-and-coefficients");
    using namespace tour::worldchannels;
    CubemapField field({e});
    std::array<CubemapField::Hit, 1> scratch;
    Check(field.Query({0, 0, 0}, scratch).empty() &&
              field.QueryDiffuse({0, 0, 0}, scratch).size() == 1,
          "sh9.diffuse-only-does-not-consume-reflection-slots");
    auto grid = std::make_unique<DiffuseProbeGrid>(field);
    Check(grid->Update(field, {0, 0, 0}, 0, rising, 0) && grid->Data().originStep[0].w >= 128.f &&
              grid->Data().originStep[1].w >= 512.f,
          "sh9.automatic-remote-terrain-coverage");
    // A broad terrain capture at +20.48 km lands four outer cells east
    // of the camera. It must not be smeared onto the central node.
    auto distant = e;
    distant.position = {20480, 0, 0};
    distant.influenceRadius = 2560;
    distant.DeriveSymmetricBox();
    CubemapField terrainField({distant});
    auto terrainGrid = std::make_unique<DiffuseProbeGrid>(terrainField);
    constexpr int outerCenter = DiffuseProbeGrid::Count + 5 + 12 * (2 + 6 * 5);
    Check(terrainGrid->Update(terrainField, {0, 0, 0}, 0, rising, 0) &&
              terrainGrid->Data().samples[outerCenter].coverage == 0 &&
              terrainGrid->Data().samples[outerCenter + 4].rgb[0][0] == 3.5f,
          "sh9.terrain-twenty-kilometres");
    const auto sample = [&](glm::vec3 p, ProbePair pair) {
        const bool active = grid->Update(field, p, 1, pair, 0);
        const auto& center = grid->Data().samples[5 + 12 * (2 + 6 * 5)];
        return active ? center.rgb[0][0] : -1.f;
    };
    Check(sample({0, 0, 0}, rising) == 3.5f && sample({0, 0, 0}, setting) == 8.5f,
          "sh9.reblend-without-camera-movement");
    Check(sample({-500, 0, 0}, setting) < 0 && sample({0, 0, 0}, rising) == 3.5f,
          "sh9.negative-ring-wrap-and-teleport");
    e.diffuseOnly = false;
    e.pinned = true;
    CubemapField pins({e});
    auto pinGrid = std::make_unique<DiffuseProbeGrid>(pins);
    Check(pinGrid->Update(pins, {0, 0, 0}, 1, rising, 0), "sh9.manual-only-coverage");
}

void TestFaceCenters() {
    // Face centers (u=v=0.5) must point along the face axes.
    struct Expect {
        smvk::CubemapFace face;
        float x, y, z;
    };
    const Expect kExpects[6] = {
        {smvk::CubemapFace::Px, 1, 0, 0},
        {smvk::CubemapFace::Nx, -1, 0, 0},
        {smvk::CubemapFace::Py, 0, 1, 0},
        {smvk::CubemapFace::Ny, 0, -1, 0},
        {smvk::CubemapFace::Pz, 0, 0, 1},
        {smvk::CubemapFace::Nz, 0, 0, -1},
    };
    for (const Expect& e : kExpects) {
        const smvk::CubemapDir d = smvk::FaceUvToDirection(e.face, 0.5f, 0.5f);
        const bool ok = std::abs(d.x - e.x) < 1e-6f && std::abs(d.y - e.y) < 1e-6f &&
                        std::abs(d.z - e.z) < 1e-6f;
        char name[64];
        std::snprintf(name, sizeof(name), "cubemap.facecenter.%s", smvk::CubemapFaceName(e.face));
        Check(ok, name);
    }
}

void TestFaceDominance() {
    // Every texel of face F must have |axis_F| >= the other components
    // (major-axis face selection maps it back to F) and be non-degenerate.
    for (int f = 0; f < 6; ++f) {
        bool ok = true;
        for (int yi = 0; yi <= 8 && ok; ++yi) {
            for (int xi = 0; xi <= 8 && ok; ++xi) {
                const float u = (float(xi) + 0.5f) / 9.0f;
                const float v = (float(yi) + 0.5f) / 9.0f;
                const smvk::CubemapDir d = smvk::FaceUvToDirection(smvk::CubemapFace(f), u, v);
                const float ax = std::abs(d.x), ay = std::abs(d.y), az = std::abs(d.z);
                if (!(ax + ay + az > 1e-6f))
                    ok = false;
                if (f == 0)
                    ok = ok && (ax >= ay && ax >= az && d.x > 0);
                if (f == 1)
                    ok = ok && (ax >= ay && ax >= az && d.x < 0);
                if (f == 2)
                    ok = ok && (ay >= ax && ay >= az && d.y > 0);
                if (f == 3)
                    ok = ok && (ay >= ax && ay >= az && d.y < 0);
                if (f == 4)
                    ok = ok && (az >= ax && az >= ay && d.z > 0);
                if (f == 5)
                    ok = ok && (az >= ax && az >= ay && d.z < 0);
            }
        }
        char name[64];
        std::snprintf(name,
                      sizeof(name),
                      "cubemap.facedominance.%s",
                      smvk::CubemapFaceName(smvk::CubemapFace(f)));
        Check(ok, name);
    }
}

void TestDirectionalFaceDemand() {
    using smvk::CubemapFace;
    using smvk::CubemapFaceBit;
    using smvk::CubemapFacesForCone;
    constexpr auto all = smvk::kAllCubemapFaces;
    Check(CubemapFacesForCone({1, 0, 0}, 0.0f) == CubemapFaceBit(CubemapFace::Px),
          "cubemap.face-demand.axis");
    Check(CubemapFacesForCone({1, 1, 1}, 0.0f) ==
              (CubemapFaceBit(CubemapFace::Px) | CubemapFaceBit(CubemapFace::Py) |
               CubemapFaceBit(CubemapFace::Pz)),
          "cubemap.face-demand.diagonal-three-faces");
    Check(CubemapFacesForCone({1, 0, 0}, 0.8f) == (all & ~CubemapFaceBit(CubemapFace::Nx)),
          "cubemap.face-demand.cone-conservative");
    Check(CubemapFacesForCone({1, 0, 0}, 3.14159265f) == all, "cubemap.face-demand.unbounded-ibl");
    Check(CubemapFacesForCone({0, 0, 0}, 0.0f) == all &&
              CubemapFacesForCone({1, 0, 0}, -1.0f) == all &&
              CubemapFacesForCone({1, 0, 0}, std::nanf("")) == all,
          "cubemap.face-demand.invalid-fails-open");

    // A sampled ray within the cone must never select a face outside
    // the demand mask, including near cube edges and at face corners.
    bool conservative = true;
    for (int x = -4; x <= 4; ++x)
        for (int y = -4; y <= 4; ++y)
            for (int z = -4; z <= 4; ++z) {
                const glm::vec3 dir{float(x), float(y), float(z)};
                if (glm::dot(dir, dir) == 0.0f)
                    continue;
                const glm::vec3 axis = glm::normalize(dir);
                for (float angle : {0.0f, 0.2f, 0.6f, 1.0f, 1.5f, 2.4f}) {
                    const auto mask = CubemapFacesForCone(axis, angle);
                    for (int a = -4; a <= 4; ++a)
                        for (int b = -4; b <= 4; ++b)
                            for (int c = -4; c <= 4; ++c) {
                                const glm::vec3 ray{float(a), float(b), float(c)};
                                if (glm::dot(ray, ray) == 0.0f)
                                    continue;
                                const glm::vec3 n = glm::normalize(ray);
                                if (glm::dot(axis, n) < std::cos(angle) - 1e-6f)
                                    continue;
                                const float mx =
                                    std::max({std::abs(n.x), std::abs(n.y), std::abs(n.z)});
                                if (std::abs(n.x) >= mx - 1e-6f)
                                    conservative &=
                                        (mask & CubemapFaceBit(n.x >= 0 ? CubemapFace::Px
                                                                        : CubemapFace::Nx)) != 0;
                                if (std::abs(n.y) >= mx - 1e-6f)
                                    conservative &=
                                        (mask & CubemapFaceBit(n.y >= 0 ? CubemapFace::Py
                                                                        : CubemapFace::Ny)) != 0;
                                if (std::abs(n.z) >= mx - 1e-6f)
                                    conservative &=
                                        (mask & CubemapFaceBit(n.z >= 0 ? CubemapFace::Pz
                                                                        : CubemapFace::Nz)) != 0;
                            }
                }
            }
    Check(conservative, "cubemap.face-demand.conservative-ray-sweep");
}

void TestProceduralFaces() {
    for (int f = 0; f < 6; ++f) {
        auto px = smvk::GenerateCubemapFacePixels(smvk::CubemapFace(f), 16);
        char name[64];
        std::snprintf(name,
                      sizeof(name),
                      "cubemap.fallback-size.%s",
                      smvk::CubemapFaceName(smvk::CubemapFace(f)));
        Check(px.size() == size_t(16) * 16 * 4, name);
    }
    // Faces must differ (per-face tints) so order bugs are visible.
    auto px0 = smvk::GenerateCubemapFacePixels(smvk::CubemapFace::Px, 8);
    auto px1 = smvk::GenerateCubemapFacePixels(smvk::CubemapFace::Nx, 8);
    Check(px0 != px1, "cubemap.fallback-faces-differ");
}

void TestVfsPath() {
    // Canonical bake home (gi/cubemaps/<id>.* — the textures/
    // prefix died with the ID-keyed path seam; old bake files recook).
    Check(smvk::CubemapVfsPath("sky") == "gi/cubemaps/sky.ktx2", "cubemap.vfspath");
    Check(smvk::CubemapManifestVfsPath("sponza") == "gi/cubemaps/sponza.cubemanifest",
          "cubemap.manifest-vfspath");
}

void TestManifestRoundtrip() {
    // Serialize -> parse must recover every row (cook -> runtime path).
    std::vector<smvk::CubemapManifestEntry> in(2);
    in[0].vfsPath = "textures/cubemaps/sponza_0.ktx2";
    in[0].position = glm::vec3(1.5f, 2.0f, -3.25f);
    in[0].influenceRadius = 6.0f;
    in[0].fadeRadius = 3.0f;
    in[1].vfsPath = "textures/cubemaps/sponza_1.ktx2";
    in[1].position = glm::vec3(-4.0f, 2.0f, 8.0f);
    in[1].influenceRadius = 6.0f;
    in[1].fadeRadius = 3.0f;
    const std::string text = smvk::CubemapManifestSerialize(in);
    std::vector<smvk::CubemapManifestEntry> out;
    std::string err;
    Check(smvk::CubemapManifestParse(text, out, err), "cubemap.manifest-parse");
    bool ok = out.size() == 2 && err.empty();
    for (size_t i = 0; ok && i < 2; ++i) {
        ok = out[i].vfsPath == in[i].vfsPath &&
             std::abs(out[i].position.x - in[i].position.x) < 1e-4f &&
             std::abs(out[i].position.y - in[i].position.y) < 1e-4f &&
             std::abs(out[i].position.z - in[i].position.z) < 1e-4f &&
             std::abs(out[i].influenceRadius - in[i].influenceRadius) < 1e-4f &&
             std::abs(out[i].fadeRadius - in[i].fadeRadius) < 1e-4f;
    }
    Check(ok, "cubemap.manifest-roundtrip");
    // Malformed lines + bad radii must be rejected, never half-loaded.
    std::vector<smvk::CubemapManifestEntry> bad;
    Check(!smvk::CubemapManifestParse("not-a-row\n", bad, err) && bad.empty(),
          "cubemap.manifest-reject-garbage");
    Check(!smvk::CubemapManifestParse("textures/cubemaps/a.ktx2 0 0 0 0 1\n", bad, err) &&
              bad.empty(),
          "cubemap.manifest-reject-zero-influence");
    Check(!smvk::CubemapManifestParse("", bad, err) && bad.empty(),
          "cubemap.manifest-reject-empty");
}

void TestManifestPin() {
    // Optional 7th 'pin' token: roundtrips, unknown tags rejected, and
    // pinned rows survive >32 truncation (artist probes win ties).
    std::vector<smvk::CubemapManifestEntry> in(2);
    in[0].vfsPath = "textures/cubemaps/ball_0.ktx2";
    in[0].position = glm::vec3(0.0f, 0.25f, 0.0f);
    in[0].influenceRadius = 1.5f;
    in[0].fadeRadius = 0.75f;
    in[0].pinned = true;
    in[1].vfsPath = "textures/cubemaps/sponza_0.ktx2";
    in[1].position = glm::vec3(2.0f, 2.0f, 2.0f);
    const std::string text = smvk::CubemapManifestSerialize(in);
    std::vector<smvk::CubemapManifestEntry> out;
    std::string err;
    Check(smvk::CubemapManifestParse(text, out, err), "cubemap.manifest-pin-parse");
    Check(out.size() == 2 && out[0].pinned && !out[1].pinned, "cubemap.manifest-pin-roundtrip");
    // Old 6-token rows still parse (pinned = false).
    std::vector<smvk::CubemapManifestEntry> legacy;
    Check(smvk::CubemapManifestParse("textures/cubemaps/a.ktx2 1 2 3 4 5\n", legacy, err) &&
              legacy.size() == 1 && !legacy[0].pinned,
          "cubemap.manifest-pin-legacy");
    // Unknown trailing token is rejected, never silently dropped.
    std::vector<smvk::CubemapManifestEntry> badTok;
    Check(!smvk::CubemapManifestParse("textures/cubemaps/a.ktx2 1 2 3 4 5 banana\n", badTok, err) &&
              badTok.empty(),
          "cubemap.manifest-pin-reject-tag");
    std::vector<smvk::CubemapManifestEntry> many(401);
    for (size_t i = 0; i < many.size(); ++i) {
        many[i].vfsPath = "textures/cubemaps/m_" + std::to_string(i) + ".ktx2";
        many[i].position = glm::vec3(float(i), 0.0f, 0.0f);
        many[i].influenceRadius = 4.0f;
        many[i].fadeRadius = 2.0f;
    }
    many.back().pinned = true;
    many.back().hasNight = true;
    many.back().inputHash = "0123456789abcdef";
    many.back().vfsPath = "gi/cubemaps/" + std::string(520, 'x') + ".ktx2";
    const std::string manyText = smvk::CubemapManifestSerialize(many);
    Check(smvk::CubemapManifestParse(manyText, out, err) && err.empty() &&
              out.size() == many.size() && !out.front().hasNight &&
              out[300].vfsPath == many[300].vfsPath && out.back().pinned && out.back().hasNight &&
              out.back().inputHash == many.back().inputHash &&
              out.back().NightPath() == "gi/cubemaps/" + std::string(520, 'x') + "_night.ktx2",
          "cubemap.manifest-paired-untruncated-file-order");
    Check(!smvk::CubemapManifestParse("a.ktx2 1 nan 3 4 5\n", out, err) &&
              !smvk::CubemapManifestParse("a.ktx2 1 2 3 4 5 night night\n", out, err),
          "cubemap.manifest-reject-nonfinite-and-duplicate");
}

void TestCubemapChannel() {
    using namespace tour::worldchannels;
    WorldChannels channels(7);
    Check(!channels.Register(std::make_unique<CubemapChannel>(8)) &&
              channels.Register(std::make_unique<CubemapChannel>(7)),
          "cubemap.channel.world");
    auto* channel = channels.Get<CubemapChannel>(CubemapChannel::Id);
    Check(channel && channels.Find("environment.reflections") == channel &&
              channel->Descriptor().domain == Domain::SpatialObjects,
          "cubemap.channel.lookup");
    if (!channel)
        return;

    std::vector<CubemapField::Row> rows(8192);
    for (uint32_t i = 0; i < rows.size(); ++i) {
        rows[i].position = {
            float(i % 128) * 80 - 5120, float(i % 7) * 9 - 32, float(i / 128) * 80 - 2560};
        rows[i].influenceRadius = float(2 + i % 11);
        rows[i].fadeRadius = 1;
    }
    rows[3].position = glm::vec3(500, 0, 0);
    rows[3].influenceRadius = 600;
    rows.back().pinned = true;
    rows.back().hasNight = true;
    channel->Publish(std::make_shared<CubemapField>(rows));
    auto snapshot = channel->Snapshot();
    Check(snapshot->Pins().size() == 1 && snapshot->Pins()[0] == 8191 &&
              snapshot->Rows()[8191].hasNight,
          "cubemap.channel.manual-independent-of-budget");

    std::array<CubemapField::Hit, 48> scratch{};
    size_t tested = 0;
    auto first = snapshot->Query(glm::vec3(0), std::span(scratch).first(1), {}, &tested);
    Check(first.size() == 1 && first[0].row == 3 && first[0].covers && tested < rows.size() / 8,
          "cubemap.channel.far-covering-prunes-empty-space");
    std::vector<uint8_t> failed(rows.size());
    failed[8190] = 1;
    bool exact = true;
    for (uint32_t i = 0; i < 32; ++i) {
        const glm::vec3 eye = i == 0 ? rows[8190].position
                                     : glm::vec3(float(i * 337) - 5200,
                                                 float(i * 5) - 65,
                                                 float(i * 1279 % 5300) - 2600);
        std::vector<CubemapField::Hit> brute;
        for (uint32_t j = 0; j < rows.size(); ++j) {
            if (rows[j].pinned || failed[j])
                continue;
            const auto v = eye - rows[j].position;
            const float d2 = glm::dot(v, v);
            const float r = rows[j].influenceRadius + rows[j].fadeRadius;
            brute.push_back({j, d2, d2 <= r * r});
        }
        std::sort(brute.begin(), brute.end());
        auto hits = snapshot->Query(eye, scratch, failed);
        exact &= hits.size() == scratch.size();
        for (size_t j = 0; j < hits.size(); ++j)
            exact &= hits[j].row == brute[j].row && hits[j].covers == brute[j].covers;
    }
    Check(exact, "cubemap.channel.matches-linear-reference-teleports-and-failures");
    channel->Publish(std::make_shared<CubemapField>(std::vector<CubemapField::Row>(80)));
    auto ties = channel->Snapshot()->Query(glm::vec3(0), scratch);
    Check(ties.size() == 48 && ties[0].row == 0 && ties[47].row == 47 &&
              channel->Snapshot()->Query(glm::vec3(0), {}).empty(),
          "cubemap.channel.coincident-ties-and-zero-budget");
    channels.Unregister(CubemapChannel::Id);
    Check(snapshot->Rows().size() == rows.size() && snapshot->Pins().size() == 1,
          "cubemap.channel.view-survives-republish-and-unregister");
}

void TestDirectionRoundtrip() {
    // FaceUvToDirection -> DirectionToFaceUv must recover the face and
    // the uv (what the prefilter's bilinear source fetch depends on).
    bool ok = true;
    for (int f = 0; f < 6; ++f) {
        for (int yi = 0; yi <= 8 && ok; ++yi) {
            for (int xi = 0; xi <= 8 && ok; ++xi) {
                const float u = (float(xi) + 0.5f) / 9.0f;
                const float v = (float(yi) + 0.5f) / 9.0f;
                const smvk::CubemapDir d = smvk::FaceUvToDirection(smvk::CubemapFace(f), u, v);
                smvk::CubemapFace rf = smvk::CubemapFace::Px;
                float ru = 0.0f, rv = 0.0f;
                if (!smvk::DirectionToFaceUv(glm::vec3(d.x, d.y, d.z), rf, ru, rv))
                    ok = false;
                if (int(rf) != f)
                    ok = false;
                if (std::abs(ru - u) > 1e-4f || std::abs(rv - v) > 1e-4f)
                    ok = false;
            }
        }
    }
    Check(ok, "cubemap.dir-roundtrip");
    {
        smvk::CubemapFace rf = smvk::CubemapFace::Px;
        float ru = 0.0f, rv = 0.0f;
        Check(!smvk::DirectionToFaceUv(glm::vec3(0.0f), rf, ru, rv),
              "cubemap.dir-degenerate-guarded");
    }
}

void TestPrefilterUniform() {
    // Uniform capture: every prefiltered level must reproduce the
    // constant (the NdotL-weighted average of a constant field), and
    // mip 0 must be an exact copy of the base.
    const uint32_t S = 8;
    smvk::CubemapBaseFaces base;
    for (int f = 0; f < 6; ++f) {
        base[f].assign(size_t(S) * S * 4, 0.0f);
        for (size_t i = 0; i < size_t(S) * S; ++i) {
            base[f][i * 4 + 0] = 2.0f;
            base[f][i * 4 + 1] = 1.0f;
            base[f][i * 4 + 2] = 0.5f;
            base[f][i * 4 + 3] = 1.0f;
        }
    }
    smvk::CubemapMipChains chains;
    smvk::PrefilterCubemapGGX(base, S, 0, 32, chains);
    Check(chains.size() == 6, "cubemap.prefilter.faces");
    Check(chains[0].size() == smvk::CubemapFullMipCount(S), "cubemap.prefilter.levels");
    bool ok = true;
    for (int f = 0; f < 6 && ok; ++f) {
        uint32_t w = S;
        for (size_t m = 0; m < chains[f].size() && ok; ++m) {
            if (chains[f][m].size() != size_t(w) * w * 4)
                ok = false;
            for (size_t i = 0; i < size_t(w) * w && ok; ++i) {
                const float* p = &chains[f][m][i * 4];
                if (std::abs(p[0] - 2.0f) > 1e-3f || std::abs(p[1] - 1.0f) > 1e-3f ||
                    std::abs(p[2] - 0.5f) > 1e-3f || std::abs(p[3] - 1.0f) > 1e-6f)
                    ok = false;
            }
            w = std::max(1u, w / 2);
        }
    }
    Check(ok, "cubemap.prefilter.uniform-exact");
}

void TestPrefilterDeterminism() {
    // Checker capture: two runs must produce bit-identical chains
    // (bake determinism across thread schedules) and the roughest mip
    // must differ from the sharp one (convolution actually spreads).
    const uint32_t S = 8;
    smvk::CubemapBaseFaces base;
    for (int f = 0; f < 6; ++f) {
        base[f].assign(size_t(S) * S * 4, 0.0f);
        for (uint32_t y = 0; y < S; ++y)
            for (uint32_t x = 0; x < S; ++x) {
                float* p = &base[f][(size_t(y) * S + x) * 4];
                const float c = ((x + y + f) % 2 == 0) ? 4.0f : 0.25f;
                p[0] = p[1] = p[2] = c;
                p[3] = 1.0f;
            }
    }
    smvk::CubemapMipChains a, b;
    smvk::PrefilterCubemapGGX(base, S, 0, 64, a);
    smvk::PrefilterCubemapGGX(base, S, 0, 64, b);
    bool same = a.size() == b.size();
    for (size_t f = 0; same && f < a.size(); ++f) {
        if (a[f].size() != b[f].size())
            same = false;
        for (size_t m = 0; same && m < a[f].size(); ++m)
            same = a[f][m] == b[f][m];
    }
    Check(same, "cubemap.prefilter.deterministic");
    // Sharp vs roughest: the checker contrast must wash out.
    double sharpVar = 0.0, roughVar = 0.0, sharpMean = 0.0, roughMean = 0.0;
    {
        const auto& s0 = a[0][0];
        size_t n0 = s0.size() / 4;
        for (size_t i = 0; i < n0; ++i)
            sharpMean += s0[i * 4];
        sharpMean /= double(n0);
        for (size_t i = 0; i < n0; ++i) {
            const double d = s0[i * 4] - sharpMean;
            sharpVar += d * d;
        }
        sharpVar /= double(n0);
        const auto& rL = a[0].back();
        size_t nL = rL.size() / 4;
        for (size_t i = 0; i < nL; ++i)
            roughMean += rL[i * 4];
        roughMean /= double(std::max<size_t>(nL, 1));
        for (size_t i = 0; i < nL; ++i) {
            const double d = rL[i * 4] - roughMean;
            roughVar += d * d;
        }
        roughVar /= double(std::max<size_t>(nL, 1));
    }
    Check(roughVar < sharpVar, "cubemap.prefilter.rough-blurs");
}

void TestOctreeOpenSpace() {
    // Empty world: pure coverage subdivision down to maxCellSize.
    smvk::CubemapOctreeOptions oo{};
    oo.maxCellSize = 8.0f;
    oo.minCellSize = 2.0f;
    oo.maxDepth = 4;
    oo.maxProbes = 32;
    smvk::CubemapOcclusionRay open = [](const glm::vec3&, const glm::vec3&, float) {
        return false;
    };
    std::vector<smvk::CubemapPlacedProbe> a, b;
    std::string log;
    Check(smvk::BuildOctreeProbePositions(
              glm::vec3(0, 0, 0), glm::vec3(16, 8, 16), oo, open, a, log) == 8,
          "cubemap.octree-open-count");
    bool ok = a.size() == 8;
    for (const auto& p : a) {
        ok = ok && p.position.x >= 0.0f && p.position.x <= 16.0f && p.position.y >= 0.0f &&
             p.position.y <= 8.0f && p.position.z >= 0.0f && p.position.z <= 16.0f &&
             p.influenceRadius > 0.0f && p.fadeRadius >= 0.0f;
    }
    Check(ok, "cubemap.octree-open-bounds");
    // Deterministic across runs (bake must not depend on scheduling).
    smvk::BuildOctreeProbePositions(glm::vec3(0, 0, 0), glm::vec3(16, 8, 16), oo, open, b, log);
    bool same = a.size() == b.size();
    for (size_t i = 0; same && i < a.size(); ++i)
        same = a[i].position == b[i].position && a[i].influenceRadius == b[i].influenceRadius &&
               a[i].fadeRadius == b[i].fadeRadius;
    Check(same, "cubemap.octree-deterministic");
}

void TestOctreeAllSolid() {
    // Every ray blocked: everything subdivides, every center drops.
    smvk::CubemapOctreeOptions oo{};
    oo.maxCellSize = 8.0f;
    oo.minCellSize = 2.0f;
    oo.maxDepth = 4;
    oo.maxProbes = 32;
    smvk::CubemapOcclusionRay solid = [](const glm::vec3&, const glm::vec3&, float) {
        return true;
    };
    std::vector<smvk::CubemapPlacedProbe> out;
    std::string log;
    Check(smvk::BuildOctreeProbePositions(
              glm::vec3(0, 0, 0), glm::vec3(16, 8, 16), oo, solid, out, log) == 0 &&
              out.empty(),
          "cubemap.octree-all-solid-empty");
}

void TestOctreeBudget() {
    // Huge open world: growth must respect the budget AND stay complete
    // (no tail truncation — every emitted cell is kept, so the partition
    // covers the root with no holes). Conservative growth may leave a few
    // slots unused; completeness is what matters.
    smvk::CubemapOctreeOptions oo{};
    oo.maxCellSize = 8.0f;
    oo.minCellSize = 2.0f;
    oo.maxDepth = 6;
    oo.maxProbes = 32;
    smvk::CubemapOcclusionRay open = [](const glm::vec3&, const glm::vec3&, float) {
        return false;
    };
    std::vector<smvk::CubemapPlacedProbe> out;
    std::string log;
    const size_t n = smvk::BuildOctreeProbePositions(
        glm::vec3(0, 0, 0), glm::vec3(64, 64, 64), oo, open, out, log);
    bool ok = n <= 32 && n >= 8 && out.size() == n;
    uint32_t maxD = 0, minD = 99;
    for (const auto& p : out) {
        maxD = std::max(maxD, p.depth);
        minD = std::min(minD, p.depth);
    }
    // Subdivision happened (detail below root) and coarse coverage survived.
    ok = ok && maxD >= 2 && minD <= 1;
    Check(ok, "cubemap.octree-budget");
}

void TestOctreeDegenerate() {
    // Flat/empty bounds: single fallback probe, never zero output.
    smvk::CubemapOctreeOptions oo{};
    smvk::CubemapOcclusionRay open = [](const glm::vec3&, const glm::vec3&, float) {
        return false;
    };
    std::vector<smvk::CubemapPlacedProbe> out;
    std::string log;
    Check(smvk::BuildOctreeProbePositions(
              glm::vec3(1, 2, 3), glm::vec3(1, 2, 3), oo, open, out, log) == 1 &&
              out.size() == 1,
          "cubemap.octree-degenerate");
}

void TestOctreeFloorBvh() {
    // Real BVH: 10x10 floor quad at y=0, bounds above it. Probes must be
    // kept in the air (down-ray blocked alone never embeds) and stay in
    // budget and in bounds.
    std::vector<glm::vec3> pos = {
        {-5, 0, -5},
        {5, 0, -5},
        {5, 0, 5},
        {-5, 0, 5},
    };
    std::vector<uint32_t> idx = {0, 1, 2, 0, 2, 3};
    tour::TriangleBvh bvh;
    bvh.Build(pos, idx);
    smvk::CubemapOctreeOptions oo{};
    oo.maxCellSize = 8.0f;
    oo.minCellSize = 1.0f;
    oo.maxDepth = 4;
    oo.maxProbes = 32;
    smvk::CubemapOcclusionRay occ = [&](const glm::vec3& o, const glm::vec3& d, float m) {
        tour::TriangleBvh::Hit h{};
        return bvh.Raycast(o, d, m, h);
    };
    std::vector<smvk::CubemapPlacedProbe> out;
    std::string log;
    const size_t n = smvk::BuildOctreeProbePositions(
        glm::vec3(-5, 0, -5), glm::vec3(5, 4, 5), oo, occ, out, log);
    bool ok = n > 0 && n <= 32 && out.size() == n;
    for (const auto& p : out)
        ok = ok && p.position.y >= 0.0f;
    Check(ok, "cubemap.octree-floor-bvh");
}

void TestOctreeSeekLight() {
    // Single cell (maxDepth 0): the emit must relocate from the dark
    // center (sideways/down blocked for x<1) to the open +X face.
    smvk::CubemapOctreeOptions oo{};
    oo.maxDepth = 0;
    oo.maxProbes = 32;
    smvk::CubemapOcclusionRay wall = [](const glm::vec3& o, const glm::vec3& d, float) {
        return (d.y < 0.5f) && (o.x < 1.0f);
    };
    std::vector<smvk::CubemapPlacedProbe> out;
    std::string log;
    const size_t n = smvk::BuildOctreeProbePositions(
        glm::vec3(-8, 0, -8), glm::vec3(8, 8, 8), oo, wall, out, log);
    bool ok = n == 1 && out.size() == 1 && std::abs(out[0].position.x - 8.0f) < 1e-4f;
    Check(ok, "cubemap.octree-seek-relocates");
}

void TestProbeLightPacking() {
    // Probes ride the FP light buffer tail as type-2 entries: packing must
    // be exact (bindless/mips bit-exact in float) and the layout frozen.
    Check(sizeof(smvk::ForwardPlusLight) == 96, "cubemap.probe-pack.size");
    // Fitted box: center=(1,2,3), box [0..4, 1..5, 2..7] -> minus-plane
    // distances (1,1,1), plus-plane distances (3,3,4).
    const auto L = smvk::MakeProbeLightEntry(
        glm::vec3(1, 2, 3), 6.0f, 2.0f, 500, 8, glm::vec3(0, 1, 2), glm::vec3(4, 5, 7));
    Check(L.type == smvk::kForwardPlusProbe, "cubemap.probe-pack.type");
    Check(L.range == 8.0f, "cubemap.probe-pack.range");
    bool ok = L.direction.x == 2.0f && static_cast<uint32_t>(L.direction.y) == 500u &&
              static_cast<uint32_t>(L.direction.z) == 8u;
    Check(ok, "cubemap.probe-pack.direction");
    ok = L.color.x == 1.0f && L.color.y == 1.0f && L.color.z == 1.0f && L.intensity == 3.0f &&
         L.innerAngle == 3.0f && L.outerAngle == 4.0f;
    Check(ok, "cubemap.probe-pack.box-planes");
    Check(L.shadowTile == -1 && L.shadowMapIndex == -1 && L.cookieIndex == -1,
          "cubemap.probe-pack.inert");
    const auto pair = smvk::MakeProbeLightEntry(
        glm::vec3(1, 2, 3), 6.0f, 2.0f, 500, 8, glm::vec3(0, 1, 2), glm::vec3(4, 5, 7), 720, .375f);
    Check(pair.cookieIndex == 720 && pair.color.w == .375f && pair.direction == L.direction &&
              pair.range == L.range && pair.type == L.type && pair.flags == 0,
          "cubemap.probe-pack.pair");
    // Degenerate (min == max == center) packs the all-zero "no fitted
    // box" sentinel the shader detects.
    const auto L0 = smvk::MakeProbeLightEntry(
        glm::vec3(1, 2, 3), 6.0f, 2.0f, 500, 8, glm::vec3(1, 2, 3), glm::vec3(1, 2, 3));
    ok = L0.color.x == 0.0f && L0.color.y == 0.0f && L0.color.z == 0.0f && L0.intensity == 0.0f &&
         L0.innerAngle == 0.0f && L0.outerAngle == 0.0f;
    Check(ok, "cubemap.probe-pack.no-box-sentinel");
}

void TestRhiHelpers() {
    Check(smvk::IsCubemapLayerCount(6), "cubemap.rhi.layers6");
    Check(smvk::IsCubemapLayerCount(12), "cubemap.rhi.layers12");
    Check(!smvk::IsCubemapLayerCount(1), "cubemap.rhi.layers1");
    Check(!smvk::IsCubemapLayerCount(5), "cubemap.rhi.layers5");
    const smvk::ImageCreateInfo ci =
        smvk::MakeCubemapCreateInfo(256, smvk::Format::RGBA8_UNorm, 9, 1);
    Check(ci.isCubemap, "cubemap.rhi.make-flag");
    Check(ci.arrayLayers == 6, "cubemap.rhi.make-layers");
    Check(ci.extent.width == 256 && ci.extent.height == 256, "cubemap.rhi.make-extent");
    Check(ci.type == smvk::ImageType::Image2D, "cubemap.rhi.make-type");
    const smvk::SamplerCreateInfo sci = smvk::CubemapSampler();
    Check(sci.addressU == smvk::AddressMode::ClampToEdge &&
              sci.addressV == smvk::AddressMode::ClampToEdge &&
              sci.addressW == smvk::AddressMode::ClampToEdge,
          "cubemap.rhi.sampler-clamp");
}

// ---------------------------------------------------------------------------
// Probe pre-mix: NDF blend weights (the Remember Me transition-region
// formula, CPU mirror in probepremix.h; the GPU weights pass implements
// the same math - these tests pin the shared semantics).
// ---------------------------------------------------------------------------
void TestProbePremixNdfWeights() {
    using smvk::probepremix::kMaxBlendProbes;
    using smvk::probepremix::NdfCandidate;

    // Zero candidates: all zero.
    {
        float w[kMaxBlendProbes] = {};
        smvk::probepremix::ComputeNdfWeights(nullptr, 0, w);
        bool ok = true;
        for (float f : w)
            ok = ok && f == 0.0f;
        Check(ok, "cubemap.ndf.zero-candidates");
    }
    // One candidate: exclusive weight 1 (the a-term divides by N-1 = 0 -
    // the formula degenerates; the published fix).
    {
        NdfCandidate cands[] = {{7, 0.4f, 3.0f}};
        float w[kMaxBlendProbes] = {};
        smvk::probepremix::ComputeNdfWeights(cands, 1, w);
        Check(w[0] == 1.0f, "cubemap.ndf.one-candidate");
    }
    // One candidate plus out-of-influence ones: still exclusive 1.
    {
        NdfCandidate cands[] = {{7, 0.4f, 3.0f}, {9, 1.0f, 5.0f}};
        float w[kMaxBlendProbes] = {};
        smvk::probepremix::ComputeNdfWeights(cands, 2, w);
        Check(w[0] == 1.0f && w[1] == 0.0f, "cubemap.ndf.one-candidate-plus-out");
    }
    // An INNER hit (d <= 0): the designated dominant EXCLUSIVE. Two inner
    // hits: the widest influence wins (the validated wide-first policy).
    {
        NdfCandidate cands[] = {{7, 0.4f, 3.0f}, {9, 0.0f, 3.0f}, {11, 0.0f, 6.0f}};
        float w[kMaxBlendProbes] = {};
        smvk::probepremix::ComputeNdfWeights(cands, 3, w);
        Check(w[0] == 0.0f && w[1] == 0.0f && w[2] == 1.0f, "cubemap.ndf.inner-hit-widest-wins");
    }
    // The published two-probe example (the article's table): d_A = 0.2,
    // d_B = 0.6 -> 85.7% / 14.3%.
    {
        NdfCandidate cands[] = {{7, 0.2f, 4.0f}, {9, 0.6f, 4.0f}};
        float w[kMaxBlendProbes] = {};
        smvk::probepremix::ComputeNdfWeights(cands, 2, w);
        Check(std::abs(w[0] - 6.0f / 7.0f) < 1e-4f && std::abs(w[1] - 1.0f / 7.0f) < 1e-4f,
              "cubemap.ndf.published-two-probe-example");
    }
    // The transition formula normalizes over the in-influence set (sum 1)
    // and never emits negative weights (a clamps at d = S_d).
    {
        NdfCandidate cands[] = {
            {3, 0.05f, 2.0f}, {5, 0.5f, 3.0f}, {8, 0.95f, 4.0f}, {13, 0.3f, 2.5f}};
        float w[kMaxBlendProbes] = {};
        smvk::probepremix::ComputeNdfWeights(cands, 4, w);
        float sum = 0.0f;
        bool nonneg = true;
        for (float f : w) {
            sum += f;
            nonneg = nonneg && f >= 0.0f;
        }
        Check(nonneg && std::abs(sum - 1.0f) < 1e-4f && w[0] >= w[1],
              "cubemap.ndf.normalized-nonneg-nearer-wins");
    }
}

} // namespace

int main() {
    TestProbeCensus();
    TestSolarDiffuseProbes();
    TestFaceCenters();
    TestFaceDominance();
    TestDirectionalFaceDemand();
    TestProceduralFaces();
    TestVfsPath();
    TestManifestRoundtrip();
    TestManifestPin();
    TestCubemapChannel();
    TestOctreeOpenSpace();
    TestOctreeAllSolid();
    TestOctreeBudget();
    TestOctreeDegenerate();
    TestOctreeFloorBvh();
    TestOctreeSeekLight();
    TestProbeLightPacking();
    TestDirectionRoundtrip();
    TestPrefilterUniform();
    TestPrefilterDeterminism();
    TestProbePremixNdfWeights();
    TestRhiHelpers();
    std::cout << "checks=" << g_checks << " failures=" << g_failures << "\n";
    return g_failures == 0 ? 0 : 1;
}
