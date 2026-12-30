// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// GPU-free regression for live prefab source -> parent instance previews.
// This is the *same policy* used by the editor's second WorldSession.
#include "../editor/src/editor_prefab_files.h"
#include "../editor/src/editor_prefab_layers.h"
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

static void TestSourcePublication() {
    namespace fs = std::filesystem;
    using namespace editor::prefab;
    using Output = tour::io::StagedOutput;
    const auto dir = fs::temp_directory_path() / ("tour_prefab_" + tour::GenerateUuid());
    if (!fs::create_directory(dir)) {
        CHECK(false);
        return;
    }
    const auto source = dir / "source.tour", variant = dir / "variant.tour";
    tour::Doc base;
    auto& root = base.references.emplace_back();
    root.root = true;
    root.name = "Actor";
    root.source = "content/actor.geometry";
    std::string err;
    CHECK(Publish(source, base, {}, false, err));
    std::vector<tour::PrefabBinding::Layer> chain = {{source.string(), 0}};
    CHECK(FingerprintFile(source, chain.front().fingerprint));
    auto layer = base;
    layer.references[0].source = "content/source.tour";
    CHECK(Publish(variant, layer, chain, false, err));
    std::string header;
    std::getline(std::ifstream(variant), header);
    CHECK(header == "//Name: variant.tour");
    chain.push_back({variant.string(), 0});
    CHECK(FingerprintFile(variant, chain.back().fingerprint));
    CHECK(!Publish(variant, base, chain, false, err)); // concurrent create
    CHECK(CheckSources(chain, err));
    base.commands.emplace_back().verb = tour::Verb::SetStatic;
    Output::testFault = [](Output::Step step, const fs::path&) {
        return step == Output::Step::Install ? std::make_error_code(std::errc::io_error)
                                             : std::error_code{};
    };
    CHECK(!Publish(source, base, chain, true, err));
    Output::testFault = nullptr;
    CHECK(CheckSources(chain, err));
    {
        std::ofstream changed(variant, std::ios::app);
        changed << "# newer\n";
    }
    CHECK(!Publish(source, base, chain, true, err)); // changed nearer layer
    uint64_t after{};
    CHECK(FingerprintFile(source, after) && after == chain.front().fingerprint);
    CHECK(FingerprintFile(variant, chain.back().fingerprint));
    CHECK(Publish(source, base, chain, true, err));
    CHECK(FingerprintFile(source, after) && after != chain.front().fingerprint);
    fs::remove(variant);
    fs::remove(source);
    CHECK(fs::is_empty(dir));
    fs::remove(dir);
}

static void TestLayerTransfer() {
    using namespace editor::prefab;
    using tour::Verb;
    tour::ReferenceLayout layout;
    tour::PrefabBinding binding;
    binding.firstNode = 100;
    binding.nodeEnd = 120;
    binding.firstLocalNode = 1;
    tour::ReferenceCmd ref;
    ref.nameSpace = "boss:east";
    Layers model;
    model.files.resize(2);
    auto cmd = [](Verb v, unsigned n, std::string name = "", std::string uuid = "") {
        Command c;
        c.node = n;
        c.verb = v;
        c.name = name;
        c.uuid = uuid;
        c.vec.x = float(n);
        return c;
    };
    model.files[1].commands = {
        cmd(Verb::SetUuid, 2, "", "base"), cmd(Verb::SetScale, 2), cmd(Verb::SetTranslate, 2)};
    model.files[0].commands = {cmd(Verb::SetUuid, 2, "", "variant"), cmd(Verb::SetTranslate, 2)};
    Doc scene;
    scene.commands = {cmd(Verb::SetTranslate, 1),
                      cmd(Verb::SetTranslate, 99),
                      cmd(Verb::SetTranslate, 101, "boss:east:rig:arm", "instance"),
                      cmd(Verb::SetTranslate, 101, "boss:east:rig:arm", "instance"),
                      cmd(Verb::SetScale, 101, "boss:east:rig:arm", "instance"),
                      cmd(Verb::AssignMaterial, 101),
                      cmd(Verb::SetTranslate, 120),
                      cmd(Verb::SetTranslate, tour::kCreateTransformRefBase)};
    model.collect(scene, layout, binding, ref);
    CHECK(model.edits == 2 && model.rows.size() == 2);
    const Property position{2, Verb::SetTranslate, {}};
    const Property scale{2, Verb::SetScale, {}};
    std::string error;
    auto base = model.files[1];
    CHECK(!model.transfer(scene, {position, scale}, &base, 2, error));
    CHECK(!error.empty() && base.commands.size() == 3 && scene.commands.size() == 8);
    CHECK(model.transfer(scene, {scale}, &base, 2, error));
    CHECK(scene.commands.size() == 7 && base.commands.size() == 3);
    CHECK(base.commands.back().node == 2 && base.commands.back().uuid == "base" &&
          base.commands.back().name == "rig:arm" && base.commands.back().vec.x == 101.f);
    auto variant = model.files[0];
    CHECK(model.transfer(scene, {position}, &variant, 1, error));
    CHECK(variant.commands.size() == 2 && variant.commands.back().uuid == "variant");
    CHECK(scene.commands.size() == 5 && scene.commands[1].node == 99 &&
          scene.commands[2].verb == Verb::AssignMaterial);
    model.collect(scene, layout, binding, ref);
    CHECK(!model.edits && model.rows.size() == 2 && !model.rows.front().local);
    CHECK(!model.transfer(scene, {position}, nullptr, 0, error));

    // A compacted page retains full document addresses. Source -p starts
    // at local row zero. The first occurrence is currently unloaded.
    layout.begin();
    layout.record({0}, "a", {1, 0}, {6, 0});
    layout.record({1}, "b", {6, 0}, {11, 0});
    layout.finish({11, 0});
    layout.unloaded.insert(0);
    layout.begin();
    layout.record({0}, "", {1, 0}, {2, 0});
    layout.record({1}, "b", {2, 0}, {7, 0});
    layout.finish({7, 0});
    binding.firstNode = 3;
    binding.nodeEnd = 7;
    binding.firstLocalNode = 0;
    scene.commands = {cmd(Verb::SetTranslate, 3), cmd(Verb::SetTranslate, 7), cmd(Verb::Rename, 7)};
    model.files.clear();
    model.collect(scene, layout, binding, ref);
    Doc created;
    CHECK(model.edits == 1 && model.rows.front().key.node == 0);
    Selection only{model.rows.front().key};
    CHECK(!model.transfer(scene, only, &created, 0, error));
    CHECK(created.commands.empty() && scene.commands.size() == 3);
    CHECK(model.transfer(scene, only, nullptr, 0, error));
    CHECK(scene.commands.size() == 2 && scene.commands.front().node == 3 &&
          scene.commands.back().verb == Verb::Rename);
}

int main() {
    TestSourcePublication();
    TestLayerTransfer();
    CheckSecondaryQuality();
    CHECK(editor::AssetStageHeight(420) == 0);
    CHECK(editor::AssetStageHeight(680) >= 300 && editor::AssetStageHeight(680) <= 380);
    CHECK(editor::AssetStageHeight(1020) == 460);
    using namespace editor::prefab_sync;
    UniqueNodes identities;
    identities.add("", 12);
    CHECK(!identities.contains("") && identities.lookup("a") == UINT32_MAX);
    identities.add("a", 0);
    CHECK(identities.lookup("a") == 0);
    identities.add("a", 15);
    CHECK(identities.contains("a") && identities.lookup("a") == UINT32_MAX);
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
