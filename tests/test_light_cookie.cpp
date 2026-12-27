// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// test_light_cookie: fixture capture preparation and asset import. Proves the
// recipe -> synthetic depth -> flat spot cookie -> .texture asset -> cluster pool
// -> cookie-uri resolution chain (the renderer's FindTextureByUri(cookieUri)
// lookup) without the editor UI. No GPU required.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include <glm/glm.hpp>

#include <Engine/App/world.h>
#include <Engine/App/world_page.h>
#include <Engine/Asset/tour.h>
#include <Engine/GI/light_cookie_bake.h>
#include <Engine/Renderer/mesh.h>
#include <Engine/Scene/scene.h>
#include <Engine/Scene/scene_tables.h>
#include <Engine/Utils/LutIo.h>

#include <source_import/asset_export.h>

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

// A spot at the origin aiming -Z (45-degree outer cone) plus one occluder:
// a filled 0.8m square at z=-2 centered on the aim axis. The square blocks
// rays with |ndcS| <= 0.2 and |ndcU| <= 0.2 (the z=-2 plane is hit at
// x = 2*ndcS, y = 2*ndcU for a 45-degree cone).
struct Fixture {
    tour::World world;
    std::string lightUuid = "0000000000000000000000000000ca11";
    std::string occluderUuid = "0000000000000000000000000000dead";
};

void BuildFixture(Fixture& f, ::tour::SceneLight::Type lightType = ::tour::SceneLight::Type::Spot) {
    auto cluster = std::make_unique<tour::WorldPage>(nullptr);
    cluster->SetOfflineMode(true);
    ::tour::TransformHierarchy& cs = cluster->m_hierarchy;
    const int root = addNode(cs, -1, 0);

    // Occluder quad (two triangles) at z=-2.
    tour::MeshData m;
    const glm::vec3 p[4] = {
        {-0.4f, -0.4f, -2.0f},
        {0.4f, -0.4f, -2.0f},
        {0.4f, 0.4f, -2.0f},
        {-0.4f, 0.4f, -2.0f},
    };
    for (const auto& q : p) {
        tour::MeshVertex iv{};
        iv.pos = q;
        iv.color = {1.0f, 1.0f, 1.0f, 1.0f};
        m.vertices.push_back(iv);
    }
    const uint32_t tris[6] = {0, 1, 2, 0, 2, 3};
    m.indices.insert(m.indices.end(), tris, tris + 6);
    m.aabbMin = {-0.4f, -0.4f, -2.0f};
    m.aabbMax = {0.4f, 0.4f, -2.0f};
    const auto mh = cluster->UploadMesh(m);
    const int ocNode = addNode(cs, root, 1);
    SetMesh(cs, uint32_t(ocNode), mh.index());
    SetNodeUuidRaw(cs, uint32_t(ocNode), f.occluderUuid);
    cs.localTransform[ocNode] = glm::mat4(1.0f);

    // Spot at the origin, aim -Z.
    ::tour::SceneLight light;
    light.type = lightType;
    light.color = glm::vec3(1.0f);
    light.intensity = 100.0f;
    light.range = 20.0f;
    light.innerConeAngle = 0.4f;
    light.outerConeAngle = 0.785398163f; // 45 deg
    const auto lh = cluster->CreateLight(light);
    const int lNode = addNode(cs, root, 1);
    SetLight(cs, uint32_t(lNode), lh.index());
    SetNodeUuidRaw(cs, uint32_t(lNode), f.lightUuid);
    cs.localTransform[lNode] = glm::mat4(1.0f);

    ::tour::markAsChanged(cs, root);
    ::tour::recalculateGlobalTransforms(cs);

    f.world.RegisterPage(std::move(cluster));
    f.world.ResolveAndFixup_pages();
}

void TestSpotCookieBake() {
    using namespace smvk;
    Fixture f;
    BuildFixture(f);

    tour::LightCookieBake recipe;
    recipe.lightUuid = f.lightUuid;
    recipe.occluderUuids = {f.occluderUuid};
    recipe.output = "content/textures/fixture_cookie.texture";
    recipe.resolution = 64;
    recipe.samples = 8;
    recipe.softnessPixels = 0.0f;
    recipe.captureDistance = 5.0f;

    ::tour::SpotCookieCapture out;
    std::string err;
    Check(::tour::PrepareSpotCookieCapture(f.world, recipe, out, err), "cookie.bake-ok");
    Check(err.empty(), "cookie.bake-no-error");
    Check(out.vertices.size() == 4 && out.indices.size() == 6, "cookie.selected-quad");
    Check(std::abs(out.tanOuter - 1.f) < 1e-5f, "cookie.45-degree-cone");
    if (out.vertices.size() == 4) {
        const auto p = out.vertices.front();
        Check(std::abs(p.x + .4f) < 1e-5f && std::abs(p.y + .4f) < 1e-5f &&
                  std::abs(p.z - 2.f) < 1e-5f,
              "cookie.spot-basis");
    }
}

void TestCookieAssetPipeline() {
    using namespace smvk;
    namespace fs = std::filesystem;
    Fixture f;
    BuildFixture(f);

    tour::LightCookieBake recipe;
    recipe.lightUuid = f.lightUuid;
    recipe.occluderUuids = {f.occluderUuid};
    recipe.output = "content/textures/fixture_cookie.texture";
    recipe.resolution = 32;
    recipe.samples = 4;
    recipe.emitterRadius = 0.0f;
    recipe.captureDistance = 5.0f;

    ::tour::SpotCookieCapture out;
    std::string err;
    Check(::tour::PrepareSpotCookieCapture(f.world, recipe, out, err), "cookie.pipe-bake-ok");

    std::vector<float> depth(32 * 32);
    depth[16 * 32 + 16] = out.nearPlane / 2.f;
    std::vector<uint8_t> rgba;
    Check(tour::ResolveSpotCookie(depth, 32, out.nearPlane, 5.f, 0.f, rgba, err), "cookie.resolve");
    // Editor/cook read an absolute disk path but bind the project-relative URI.
    const fs::path dir = "tourmaline_cookie_test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path png = dir / "fixture_cookie.png";
    const fs::path tex = dir / "fixture_cookie.texture";

    Check(tour::LutWritePng(png.string().c_str(), 32, 32, rgba.data()), "cookie.png-written");

    assets::TextureAsset ta;
    ta.guid = "5c8f1a2b3c4d5e6f708192a3b4c5d6e7";
    ta.name = "fixture_cookie";
    ta.source = "fixture_cookie.png"; // beside the .texture
    ta.colorspace = 1;                // linear: coverage is data, not color
    ta.format = 0;                    // rgba8
    ta.wrap = 1;                      // clamp-edge
    ta.filter = 0;                    // linear
    std::string aerr;
    Check(assets::SaveTextureAsset(tex, ta, aerr), "cookie.texture-written");
    Check(aerr.empty(), "cookie.texture-no-error");

    const TextureHandle h = assets::ImportTextureAssetToCluster(
        *f.world.pages[0], fs::absolute(tex), nullptr, aerr, false, nullptr, recipe.output);
    Check(h.valid(), "cookie.import-ok");
    Check(f.world.pages[0]->FindTextureByUri(recipe.output).has_value(), "cookie.uri-resolves");
    smvk::TextureHandle replaced{};
    const auto fresh = assets::ImportTextureAssetToCluster(
        *f.world.pages[0], fs::absolute(tex), nullptr, aerr, true, &replaced, recipe.output);
    Check(fresh.valid() && fresh != h && replaced == h &&
              f.world.pages[0]->FindTextureByUri(recipe.output) == fresh,
          "cookie.refresh-replaces-same-uri");
    fs::remove_all(dir, ec);
}

void TestCookieRejects() {
    using namespace smvk;
    ::tour::SpotCookieCapture out;
    std::string err;

    // A point light is rejected (spot cookies only).
    {
        Fixture f;
        BuildFixture(f, ::tour::SceneLight::Type::Point);
        tour::LightCookieBake recipe;
        recipe.lightUuid = f.lightUuid;
        recipe.occluderUuids = {f.occluderUuid};
        recipe.resolution = 32;
        recipe.samples = 4;
        recipe.captureDistance = 5.0f;
        Check(!::tour::PrepareSpotCookieCapture(f.world, recipe, out, err), "cookie.reject-point");
        Check(err.find("not a spot") != std::string::npos, "cookie.reject-point-reason");
    }
    // A stale occluder uuid fails loudly rather than baking a partial cookie.
    {
        Fixture f;
        BuildFixture(f);
        tour::LightCookieBake recipe;
        recipe.lightUuid = f.lightUuid;
        recipe.occluderUuids = {"00000000000000000000000000000000"};
        recipe.resolution = 32;
        recipe.samples = 4;
        recipe.captureDistance = 5.0f;
        Check(!::tour::PrepareSpotCookieCapture(f.world, recipe, out, err),
              "cookie.reject-stale-occluder");
        Check(err.find("not found") != std::string::npos, "cookie.reject-stale-occluder-reason");
    }
    // A missing light uuid is rejected.
    {
        Fixture f;
        BuildFixture(f);
        tour::LightCookieBake recipe;
        recipe.lightUuid = "00000000000000000000000000000001";
        recipe.occluderUuids = {f.occluderUuid};
        recipe.resolution = 32;
        recipe.samples = 4;
        recipe.captureDistance = 5.0f;
        Check(!::tour::PrepareSpotCookieCapture(f.world, recipe, out, err),
              "cookie.reject-missing-light");
        Check(err.find("not found") != std::string::npos, "cookie.reject-missing-light-reason");
    }
}

} // namespace

int main() {
    TestSpotCookieBake();
    TestCookieAssetPipeline();
    TestCookieRejects();
    std::cout << "light_cookie_tests: " << (g_checks - g_failures) << "/" << g_checks
              << " checks passed\n";
    return g_failures == 0 ? 0 : 1;
}
