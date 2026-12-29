// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// CPU-only reflected-camera tests. No Vulkan device or shader compiler.
#include "../engine/shaders/ocean_mirror.hlsl.h"
#include <Engine/Renderer/planar_draw_bounds.h>
#include <Engine/Rendergraph/planar_reflection.h>

#include <cmath>
#include <glm/gtc/matrix_transform.hpp>
#include <iostream>
#include <numeric>
#include <random>

namespace {
int checks = 0;
int failures = 0;
void Check(bool ok, const char* label) {
    ++checks;
    if (!ok) {
        ++failures;
        std::cerr << "FAIL " << label << "\n";
    }
}
bool Near(const glm::vec3& a, const glm::vec3& b, float epsilon = 1e-4f) {
    return glm::length(a - b) < epsilon;
}
void TestPlanarDrawBounds() {
    tour::PlanarDrawBounds cache;
    tour::PlanarDrawBounds::Key key{};
    key.drawCount = 100;
    Check(cache.Begin(key).empty() && cache.Begin(key).empty(), "small lists stay live");
    key.drawCount = 8192;
    Check(cache.Begin(key).empty(), "first capture is live");
    auto rows = cache.Begin(key);
    Check(rows.size() == key.drawCount, "stable scene admits the cache");
    if (rows.empty())
        return;
    rows[0] = glm::vec4(3, 5, 7, 0);
    Check(cache.Begin(key)[0] == glm::vec4(3, 5, 7, 0) && rows[1].w < 0.f,
          "zero radius and untouched rows remain distinct");
    for (auto rev : {&key.topology, &key.transforms, &key.bounds, &key.residency, &key.charts}) {
        ++*rev;
        Check(cache.Begin(key).empty(), "changed scene bypasses old bounds");
        ++*rev;
        Check(cache.Begin(key).empty(), "continuous edits never rebuild the table");
        rows = cache.Begin(key);
        Check(rows.size() == key.drawCount && rows.front().w < 0.f,
              "even same-size edits clear old rejects");
        if (!rows.empty())
            rows[0] = glm::vec4(12, 3, 5, 2);
    }
    Check(key.CanCache(true) && !key.CanCache(false), "runtime dynamic draws stay live");
    key.sourceRevision = 0;
    Check(key.CanCache(false) && cache.Begin(key).empty(), "first source revision starts cold");
    rows = cache.Begin(key);
    if (!rows.empty())
        rows.front() = glm::vec4(50, 0, 0, 1);
    rows = cache.Begin(key);
    Check(!rows.empty() && rows.front().x == 50, "unchanged source retains bounds");
    ++key.transforms;
    Check(cache.Begin(key).empty(), "in-progress transform edits discard source bounds");
    rows = cache.Begin(key);
    Check(!rows.empty() && rows.front().w < 0.f, "edited source recomputes bounds");
    ++*key.sourceRevision;
    Check(cache.Begin(key).empty(), "same-size source changes discard cached rows");
    cache.Begin(key);
    key.sourceRevision.reset();
    Check(cache.Begin(key).empty() && !key.CanCache(false), "disable tracking before runtime use");
    cache.Begin(key);
    --key.drawCount;
    Check(cache.Begin(key).empty(), "changed draw count invalidates the table");
}

void TestPlanarDistanceCandidates() {
    tour::PlanarDrawBounds cache;
    tour::PlanarDrawBounds::Key key{};
    key.drawCount = 8192;
    std::vector<uint32_t> ids(4096);
    for (uint32_t i = 0; i < ids.size(); ++i)
        ids[i] = i;
    glm::vec4 planes[6]{};
    const auto walk = [&](float x, float limit) {
        cache.Begin(key);
        return cache.Candidates(ids, {x, 0, 0}, limit, planes);
    };
    Check(walk(0, 80).size() == ids.size(), "first mirror walk stays live");
    auto bounds = cache.Begin(key);
    Check(cache.Candidates(ids, {}, 80, planes).size() == ids.size(), "warm unknown spheres");
    for (auto& sphere : bounds)
        sphere = {300, 0, 0, 1};
    bounds[333] = {86, 0, 0, 1};
    bounds[111] = {1, 0, 0, 1};
    bounds[444] = {400, 0, 0, -1};
    bounds[7777] = {0, 0, 0, 0};
    const auto compact = walk(0, 80);
    Check(compact.size() == 3 && compact[0] == 111 && compact[1] == 333 && compact[2] == 444,
          "preserve order, guard band, uncached rows");
    const auto edge = walk(5, 80);
    Check(edge.size() == 3 && edge[1] == 333, "touching sphere survives camera translation");
    ids[20] = 7777;
    const auto changed = walk(5, 80);
    Check(changed.size() == 4 && changed[0] == 7777, "same-size changed index list");
    Check(walk(5, 310).size() == ids.size(), "extended range reveals distant rows");
    Check(walk(0, 80).size() == 4 && walk(300, 80).size() == ids.size() - 3,
          "crossing guard boundary rebuilds candidates");
    planes[0] = glm::vec4(-1, 0, 0, 10);
    Check(walk(0, 80).size() == 3, "distant plane rejects static rows only");
    planes[0].w += 3;
    Check(walk(0, 80).size() == 3, "clip translation inside the guard");
    planes[0].w = 88;
    Check(walk(0, 80).size() == 4, "moving clip plane reveals rejected sphere");
    planes[0].w = 0;
    planes[0].x = 1;
    Check(walk(0, 80).size() == 4, "turn reveals original candidates");
    ++key.transforms;
    Check(walk(0, 80).size() == ids.size(), "transform edit clears distance candidates");
}

// Exercise cache hits, turns and rebuilds against the direct walk. The draw
// cap makes order observable even if two walks otherwise find the same rows.
void TestPlanarMovingView() {
    tour::PlanarDrawBounds cache;
    tour::PlanarDrawBounds::Key key{};
    key.drawCount = 8192;
    (void)cache.Begin(key);
    const auto bounds = cache.Begin(key);
    std::vector<uint32_t> ids(key.drawCount);
    std::iota(ids.begin(), ids.end(), 0u);
    std::mt19937 rng(228);
    std::uniform_real_distribution<float> pos(-5000, 5000);
    std::uniform_real_distribution<float> size(0, 150);
    const glm::vec3 origin(-244, -1020, -9030);
    for (auto& sphere : bounds)
        sphere = {origin + glm::vec3(pos(rng), pos(rng), pos(rng)), size(rng)};
    glm::vec4 planes[6]{};
    bool match = true;
    for (int step = 0; step < 128; ++step) {
        cache.Begin(key);
        const auto eye = origin + glm::vec3(16.f * step, .1f * step, -3.f * step);
        const float angle = step * .021f;
        const glm::vec3 forward(std::sin(angle), 0, std::cos(angle));
        const glm::vec3 right(forward.z, 0, -forward.x);
        const glm::vec3 up(0, 1, 0);
        const glm::vec3 edges[] = {right, -right, up, -up};
        for (size_t i = 0; i < 4; ++i) {
            const auto normal = glm::normalize(forward + edges[i]);
            planes[i] = {normal, -glm::dot(normal, eye)};
        }
        planes[4] = {0, 1, 0, 3.f * step};
        const float distance = step < 74 ? 4500.f : 2700.f;
        const auto select = [&](std::span<const uint32_t> rows) {
            std::vector<uint32_t> selected;
            for (auto id : rows) {
                const auto sphere = bounds[id];
                const glm::vec3 center(sphere);
                const auto delta = eye - center;
                const float reach = distance + sphere.w;
                if (glm::dot(delta, delta) > reach * reach)
                    continue;
                bool outside = false;
                for (auto p : planes)
                    outside |= glm::dot(glm::vec3(p), center) + p.w < -sphere.w;
                if (!outside)
                    selected.push_back(id);
                if (selected.size() >= (step % 3 ? 512u : 7u))
                    break;
            }
            return selected;
        };
        match &= select(ids) == select(cache.Candidates(ids, eye, distance, planes));
    }
    Check(match, "moving mirror preserves exact visible order and draw caps");
}

void TestReflectionCamera() {
    const auto view = glm::lookAt(glm::vec3(2, 3, 5), glm::vec3(0, 0, 0), glm::vec3(0, 1, 0));
    const glm::mat4 projection(1.0f); // projection choice is irrelevant to reflection math
    smvk::PlanarReflectionCamera reflected{};
    const glm::vec4 plane(0, 2, 0, -4); // y=2 (unnormalized)
    Check(smvk::MakePlanarReflectionCamera(view, projection, glm::vec3(2, 3, 5), plane, reflected),
          "valid plane");
    Check(Near(reflected.eye, glm::vec3(2, 1, 5)), "eye mirrored over y=2");
    Check(Near(glm::vec3(reflected.view * glm::vec4(2, 1, 5, 1)),
               glm::vec3(view * glm::vec4(2, 3, 5, 1))),
          "reflected camera view matches original eye");
    Check(Near(glm::vec3(reflected.view * glm::vec4(3, 4, -2, 1)),
               glm::vec3(view * glm::vec4(3, 0, -2, 1))),
          "reflected view reverses one half-space");
    Check(reflected.reverseWinding, "reflection reverses winding");

    smvk::PlanarReflectionCamera reversed{};
    Check(smvk::MakePlanarReflectionCamera(view, projection, glm::vec3(2, 3, 5), -plane, reversed),
          "reverse normal accepted");
    Check(Near(reflected.eye, reversed.eye), "plane sign is irrelevant");
}
void TestOceanMirrorMargin() {
    glm::mat4 projection(0.f);
    projection[0][0] = 1.f;
    projection[1][1] = -1.f;
    projection[2][0] = .003f; // temporal jitter
    projection[2][3] = -1.f;
    projection[3][2] = .1f;
    const auto wide = tour::OceanMirrorProjection(projection);
    glm::mat4 clipped{};
    Check(smvk::MakePlanarObliqueProjection(glm::mat4(1), wide, glm::vec4(0, 0, -1, -2), clipped),
          "ocean capture supports oblique near plane");
    for (float x : {-4.f, 0.f, 4.f}) {
        const glm::vec4 point(x, 1, -4, 1);
        const auto src = projection * point;
        const auto dst = clipped * point;
        const auto u = .5f + .5f * src.x / src.w;
        const auto mapped = tour::OceanMirrorU(u, tour::OceanMirrorScaleX());
        Check(std::abs(mapped - (.5f + .5f * dst.x / dst.w)) < 1.e-6f, "ocean ray aligned");
        Check(mapped > .025f && mapped < .975f, "screen edges clear reflection fade");
        Check(src.y == dst.y && src.w == dst.w, "vertical projection is unchanged");
        Check(std::abs(tour::OceanMirrorU(u, 1.f) - u) < 1.e-6f, "lake keeps its original UV");
    }
}
void TestObliqueProjection() {
    glm::mat4 projection(0.0f);
    projection[0][0] = 1.0f;
    projection[1][1] = -1.0f;
    projection[2][3] = -1.0f;
    projection[3][2] = 0.1f; // infinite reversed-Z perspective
    glm::mat4 clipped(1.0f);
    Check(smvk::MakePlanarObliqueProjection(
              glm::mat4(1), projection, glm::vec4(0, 0, -1, -2), clipped),
          "oblique projection succeeds");
    const auto on = clipped * glm::vec4(0, 0, -2, 1);
    const auto behind = clipped * glm::vec4(0, 0, -1, 1);
    const auto ahead = clipped * glm::vec4(0.5f, 0.5f, -4, 1);
    const auto original = projection * glm::vec4(0.5f, 0.5f, -4, 1);
    Check(std::abs(on.w - on.z) < 1e-5f, "receiver is near clip");
    Check(behind.z > behind.w, "geometry behind receiver clipped");
    Check(ahead.z >= 0 && ahead.z <= ahead.w, "retained geometry visible");
    Check(ahead.x == original.x && ahead.y == original.y && ahead.w == original.w,
          "capture UV unchanged");
    Check(!smvk::MakePlanarObliqueProjection(
              glm::mat4(1), projection, glm::vec4(0, 0, 1, 2), clipped),
          "wrong half-space rejected");
}
void TestCaptureBudget() {
    const auto half = smvk::PlanarCaptureExtent({1920, 1080}, 2);
    const auto quarter = smvk::PlanarCaptureExtent({1920, 1080}, 4);
    const auto tiny = smvk::PlanarCaptureExtent({1, 1}, 100);
    const auto clamped = smvk::PlanarCaptureExtent({1919, 1079}, 0);
    Check(half.width == 960 && half.height == 540, "half resolution");
    Check(quarter.width == 480 && quarter.height == 270, "quarter resolution");
    Check(tiny.width == 1 && tiny.height == 1, "nonzero tiny target");
    Check(clamped.width == 959 && clamped.height == 539, "odd dimensions and divisor clamp");
    const smvk::PlanarReflectionSettings settings{};
    Check(settings.maxDraws == 512 && settings.resolutionDivisor == 2 && !settings.includeMasked,
          "cheap defaults");
}
void TestWaterMirrorBudget() {
    const auto calm = smvk::WaterMirrorExtent({1920, 1080}, false);
    const auto scaled = smvk::WaterMirrorExtent({2880, 1620}, false);
    const auto rough = smvk::WaterMirrorExtent({2880, 1620}, true);
    const auto portrait = smvk::WaterMirrorExtent({1440, 2560}, false);
    const auto huge = smvk::WaterMirrorExtent({7680, 4320}, false);
    const auto thin = smvk::WaterMirrorExtent({2500, 1}, false);
    Check(calm.width == 960 && calm.height == 540, "calm 1080p stays half resolution");
    Check(scaled.width == 960 && scaled.height == 540, "calm capture limits the long edge");
    Check(rough.width == 720 && rough.height == 405, "rough water uses quarter resolution");
    Check(portrait.width == 540 && portrait.height == 960, "portrait aspect preserved");
    Check(huge.width == 1920 && huge.height == 1080, "quarter resolution floor");
    Check(thin.height == 1, "thin mirror stays nonempty");
    Check(smvk::RoughWaterMirror(false, .8f, 0.f), "rough sea enters reduced mode");
    Check(smvk::RoughWaterMirror(false, 0.f, .9f), "heavy rain enters reduced mode");
    Check(!smvk::RoughWaterMirror(false, .7f, 0.f) && smvk::RoughWaterMirror(true, .7f, 0.f),
          "weather hysteresis");
    Check(!smvk::RoughWaterMirror(true, .5f, .5f), "calm weather restores detail");
}

void TestReceiverCrop() {
    // Identity clip space: a small front-facing receiver must shrink both axes.
    smvk::PlanarReceiverCrop crop{};
    Check(
        smvk::MakePlanarReceiverCrop(
            glm::mat4(1), glm::vec4(0, 0, 1, -0.5f), glm::vec3(0, 0, 0.5f), 0.1f, {960, 540}, crop),
        "small receiver visible");
    Check(crop.extent.width < 960 && crop.extent.height < 540, "small receiver crops target");
    const auto left = crop.transform * glm::vec4(-0.1f, 0, 0.5f, 1);
    Check(left.x >= -left.w && left.x <= left.w, "receiver edge retained");
    Check(
        !smvk::MakePlanarReceiverCrop(
            glm::mat4(1), glm::vec4(0, 0, 1, -0.5f), glm::vec3(3, 0, 0.5f), 0.1f, {960, 540}, crop),
        "offscreen receiver rejected");
    Check(
        smvk::MakePlanarReceiverCrop(
            glm::mat4(1), glm::vec4(0, 0, 1, -0.5f), glm::vec3(0, 0, 0.5f), 0, {960, 540}, crop) &&
            crop.extent.width == 960 && crop.extent.height == 540,
        "unbounded fallback");
    Check(smvk::MakePlanarReceiverCrop(
              glm::mat4(1), glm::vec4(0, 1, 0, 0), glm::vec3(0, 0, 0.5f), 0.1f, {960, 540}, crop) &&
              crop.extent.height <= 32,
          "edge-on receiver conservatively shrinks height");
}
void TestInvalidPlane() {
    smvk::PlanarReflectionCamera camera{};
    Check(!smvk::MakePlanarReflectionCamera(
              glm::mat4(1), glm::mat4(1), glm::vec3(1), glm::vec4(0), camera),
          "zero plane rejected");
    Check(!smvk::MakePlanarReflectionCamera(
              glm::mat4(1), glm::mat4(1), glm::vec3(1), glm::vec4(0, 0, 0, 1), camera),
          "zero normal rejected");
    glm::vec4 normalized{};
    Check(smvk::NormalizePlanarPlane(glm::vec4(0, 3, 0, -6), normalized),
          "plane normalization succeeds");
    Check(std::abs(normalized.y - 1) < 1e-5f && std::abs(normalized.w + 2) < 1e-5f,
          "plane offset normalizes");
}
} // namespace

int main() {
    TestPlanarDrawBounds();
    TestPlanarDistanceCandidates();
    TestPlanarMovingView();
    TestReflectionCamera();
    TestInvalidPlane();
    TestObliqueProjection();
    TestOceanMirrorMargin();
    TestCaptureBudget();
    TestWaterMirrorBudget();
    TestReceiverCrop();
    std::cout << "checks=" << checks << " failures=" << failures << "\n";
    return failures ? 1 : 0;
}
