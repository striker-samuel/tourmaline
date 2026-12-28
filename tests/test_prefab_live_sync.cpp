// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// GPU-free regression for live prefab source -> parent instance previews.
// This is the *same policy* used by the editor's second WorldSession.
#include "../editor/src/editor_prefab_sync.h"
#include "../editor/src/editor_secondary_view.h"
#include "../editor/src/editor_world_session.h"
#include <Engine/App/app.h>
#include <cassert>
#include <cmath>
#include <glm/mat4x4.hpp>
#include <iostream>
#include <string>
#include <unordered_map>
#include <vector>

static int g_failures = 0;
#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            std::cerr << "FAIL " << __FILE__ << ':' << __LINE__ << ": " << #expr << "\n";          \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (false)

static glm::mat4 At(float x) {
    glm::mat4 m(1.0f);
    m[3].x = x;
    return m;
}
static void CheckSecondaryQuality() {
    using tour::AmbientMode;
    tour::RenderQualityConfig scene{};
    scene.rayTracedSunShadowsEnabled = true;
    scene.opacityMicromapsEnabled = true;
    scene.renderScale = .75f;
    // A second TLAS publication invalidates descriptors already bound for the primary scene.
    static_assert(tour::AmbientModeFromQuality(7) == AmbientMode::Ddgi);
    static_assert(tour::AmbientModeFromQuality(1) == AmbientMode::Baked);
    tour::App host;
    auto renderer = std::make_unique<tour::WorldRenderer>(host);
    for (auto mode : {AmbientMode::All,
                      AmbientMode::Probes,
                      AmbientMode::SkyIbl,
                      AmbientMode::Off,
                      AmbientMode::Baked,
                      AmbientMode::Ddgi,
                      AmbientMode::DdgiBaked}) {
        renderer->SetAmbientMode(mode);
        CHECK(renderer->GetAmbientMode() == mode);
    }
    tour::RenderQualityConfig pagesOnly{};
    tour::SettingsRegistry::Gi preset{};
    preset.source = tour::SettingsRegistry::GiSource::Pages;
    tour::ApplyGiPreset(pagesOnly, preset);
    renderer->PushGiPreset(pagesOnly);
    renderer->RegisterBakePage(0, 0, 0);
    renderer->SetBakeEnabled(true);
    CHECK(renderer->BakeBusy() && renderer->GetAmbientMode() == AmbientMode::All);
    renderer->SetAmbientMode(AmbientMode::DdgiBaked);
    CHECK(renderer->BakeBusy());
    renderer->SetBakeEnabled(false);
    CHECK(!renderer->BakeBusy());
    for (auto mode : {AmbientMode::Ddgi, AmbientMode::All}) {
        scene.giMode = int(mode);
        const auto preview = editor::SecondaryQuality(scene);
        CHECK(preview.giMode == int(AmbientMode::SkyIbl));
        CHECK(!preview.rayTracedSunShadowsEnabled && !preview.opacityMicromapsEnabled);
        CHECK(preview.renderScale == scene.renderScale);
        CHECK(scene.giMode == int(mode) && scene.rayTracedSunShadowsEnabled &&
              scene.opacityMicromapsEnabled);
    }
    for (auto mode :
         {AmbientMode::Off, AmbientMode::SkyIbl, AmbientMode::Probes, AmbientMode::Baked}) {
        scene.giMode = int(mode);
        const auto preview = editor::SecondaryQuality(scene);
        CHECK(preview.giMode == int(mode));
        CHECK(!preview.rayTracedSunShadowsEnabled && !preview.opacityMicromapsEnabled);
    }
}

int main() {
    CheckSecondaryQuality();
    CHECK(editor::AssetStageHeight(420) == 0);
    CHECK(editor::AssetStageHeight(680) >= 300 && editor::AssetStageHeight(680) <= 380);
    CHECK(editor::AssetStageHeight(1020) == 460);
    using namespace editor::prefab_sync;
    std::unordered_map<uint32_t, glm::mat4> original, applied;
    glm::mat4 sceneA = At(1), sceneB = At(1), overridden = At(8);
    const glm::mat4 authored = At(1);
    // Two occurrences of the same prefab preview the same source edit.
    CHECK(Apply(original, applied, 11, authored, At(4), sceneA, false));
    CHECK(Apply(original, applied, 19, authored, At(4), sceneB, false));
    CHECK(Near(sceneA, At(4)) && Near(sceneB, At(4)));
    // An explicit per-occurrence parent transform stays untouched.
    CHECK(!Apply(original, applied, 25, authored, At(4), overridden, false));
    CHECK(Near(overridden, At(8)));
    // Source Undo propagates to every occurrence, retaining overrides.
    CHECK(Apply(original, applied, 11, authored, authored, sceneA, false));
    CHECK(Apply(original, applied, 19, authored, authored, sceneB, false));
    CHECK(original.empty() && applied.empty());
    CHECK(Near(sceneA, authored) && Near(sceneB, authored));
    // Same source re-edited, Save establishes a NEW revert baseline.
    CHECK(Apply(original, applied, 11, authored, At(3), sceneA, false));
    CHECK(Apply(original, applied, 19, authored, At(3), sceneB, false));
    Commit(original, applied);
    CHECK(!RestoreOne(original, applied, 11, sceneA));
    CHECK(!RestoreOne(original, applied, 19, sceneB));
    CHECK(Near(sceneA, At(3)) && Near(sceneB, At(3)));
    // The next edit must use the *saved* source as the new base.
    CHECK(Apply(original, applied, 11, At(3), At(5), sceneA, false));
    CHECK(Apply(original, applied, 19, At(3), At(5), sceneB, false));
    CHECK(Apply(original, applied, 11, At(3), At(3), sceneA, false));
    CHECK(Apply(original, applied, 19, At(3), At(3), sceneB, false));
    CHECK(Near(sceneA, At(3)) && Near(sceneB, At(3)));
    // An external parent edit during a preview is NOT rolled back.
    CHECK(Apply(original, applied, 11, At(3), At(9), sceneA, false));
    sceneA = At(21);
    CHECK(!RestoreOne(original, applied, 11, sceneA));
    CHECK(Near(sceneA, At(21)));
    // If an instance override is now owned by parent editing, stop
    // tracking it immediately and never overwrite its pose.
    sceneB = At(3);
    CHECK(Apply(original, applied, 19, At(3), At(7), sceneB, false));
    CHECK(!Apply(original, applied, 19, At(3), At(8), sceneB, true));
    CHECK(Near(sceneB, At(7)));
    CHECK(!RestoreOne(original, applied, 19, sceneB));
    CHECK(Near(sceneB, At(7)));
    // Non-finite matrices never pass as equal/safe to overwrite.
    glm::mat4 invalid = At(2);
    invalid[0][0] = NAN;
    CHECK(!Near(invalid, invalid));
    // Legacy migration must use explicit cluster-local mapping, not
    // the merged node index minus one (references and holes break it).
    const std::vector<uint32_t> mapping{1, 40, UINT32_MAX, 83, 2};
    const auto needed = LegacyIdentityCandidates(
        mapping, [](uint32_t merged) { return merged == 40 || merged == 83; });
    CHECK(needed.size() == 2);
    CHECK(needed[0].first == 1 && needed[0].second == 40);
    CHECK(needed[1].first == 3 && needed[1].second == 83);
    // Per-world selection restoration rejects stale IDs from a different
    // hierarchy and remains safe when no primary selection survives.
    {
        using editor::world_session::RestoreSelection;
        const auto normal = RestoreSelection(2, {1, 2, 2, 9}, 4);
        CHECK(normal.primary == 2);
        CHECK((normal.nodes == std::vector<uint32_t>{1, 2}));
        const auto stalePrimary = RestoreSelection(99, {1, 3, 8}, 4);
        CHECK(stalePrimary.primary == 3);
        CHECK((stalePrimary.nodes == std::vector<uint32_t>{1, 3}));
        const auto empty = RestoreSelection(99, {8, 9}, 4);
        CHECK(empty.primary == UINT32_MAX && empty.nodes.empty());
        const auto noWorld = RestoreSelection(0, {0}, 0);
        CHECK(noWorld.primary == UINT32_MAX && noWorld.nodes.empty());
        const auto lonePrimary = RestoreSelection(1, {}, 3);
        CHECK(lonePrimary.primary == 1 && lonePrimary.nodes.empty());
    }
    std::cout << "PrefabLiveSyncTests passed\n";
    return g_failures ? 1 : 0;
}
