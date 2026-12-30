// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// asset-ops tests: the asset browser's delete planning/execution
// (editor/editor_asset_ops.h) — pure filesystem logic, no ImGui.
//
// What it pins down:
//   1. standalone files plan as [file + .meta sidecar] (no orphan GUIDs).
//   2. protected structure refuses (project root, the tourproj marker,
//      the owned artifact cache) and outside-project paths refuse.
//   3. manifest-derived assets (.mesh listed in a sibling .gltf.meta)
//      refuse alone; the source .gltf plans its derived set with it.
//   4. cook assets note that the blob payload stays.
//   5. directories plan recursively; execution removes everything.

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "editor_asset_browser_nav.h"
#include "editor_asset_creation.h"
#include "editor_asset_dcc.h"
#include "editor_asset_inspect.h"
#include "editor_asset_ops.h"
#include "editor_hierarchy.h"
#include "editor_live_preview_policy.h"
#include "editor_outliner.h"
#include "editor_pick_bounds.h"
#include "editor_pick_meshlets.h"
#include "editor_watch_routes.h"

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

std::string Root() {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path dir = fs::temp_directory_path(ec) / "tourmaline_assetops";
    fs::remove_all(dir, ec);
    fs::create_directories(dir / "content" / "models", ec);
    fs::create_directories(dir / "content" / "scenes", ec);
    fs::create_directories(dir / "artifacts", ec);
    return dir.generic_string();
}

void Write(const std::string& path, const std::string& text) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f << text;
}

constexpr const char* kGuidA = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
constexpr const char* kGuidB = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
constexpr const char* kGuidC = "cccccccccccccccccccccccccccccccc";
constexpr const char* kGuidD = "dddddddddddddddddddddddddddddddd";
constexpr const char* kGuidE = "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee";

// ---------------------------------------------------------------------------
// The watched-project ROUTING TABLE (editor_watch_routes.h — the item-16
// classifier ConsumeWatchedProjectChanges switches on): a real scratch
// tree pins which settled change lands in which funnel. The contract
// this guards: a texture SOURCE (image beside its .texture) must reach
// the live-refresh funnel, a BARE image must NOT (it would pool-swap
// something that is not a .texture asset), and the .tour log-only rule
// must never rot into an auto-replay.
// ---------------------------------------------------------------------------

void TestWatchRoutes() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec) / "tourmaline_watchroutes";
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const auto touch = [&dir](const char* name) {
        Write((dir / name).generic_string(), "x");
        return dir / name;
    };
    using R = editor::WatchRoute;
    Check(editor::ClassifyWatchedChange(touch("scene.gltf")) == R::GltfSource, "watchroute.gltf");
    Check(editor::ClassifyWatchedChange(touch("model.GLB")) == R::GltfSource,
          "watchroute.glb-case-insensitive");
    Check(editor::ClassifyWatchedChange(touch("statue.obj")) == R::GltfSource, "watchroute.obj");
    Check(editor::ClassifyWatchedChange(touch("asset.meta")) == R::MetaSidecar, "watchroute.meta");
    Check(editor::ClassifyWatchedChange(touch("game.tour")) == R::TourDoc, "watchroute.tour");
    Check(editor::ClassifyWatchedChange(touch("game.tourrecipe")) == R::TourDoc,
          "watchroute.tourrecipe");
    // The texture leg: an image BESIDE its .texture asset.
    {
        touch("brick.png");
        touch("brick.texture");
        Check(editor::ClassifyWatchedChange(dir / "brick.png") == R::TextureSource,
              "watchroute.texture-source");
        Check(editor::ClassifyWatchedChange(dir / "brick.ktx2") == R::TextureSource,
              "watchroute.texture-source-ktx2-sibling-covers");
    }
    // A BARE image (no .texture beside it): Other — glTF source images
    // ride the artifact's content digest, never a pool swap.
    Check(editor::ClassifyWatchedChange(touch("bare.jpg")) == R::Other,
          "watchroute.bare-image-other");
    Check(editor::ClassifyWatchedChange(touch("note.txt")) == R::Other, "watchroute.other");
    // Case-insensitive extension match (a DCC saving X.PNG).
    {
        touch("UPPER.PNG");
        Check(editor::ClassifyWatchedChange(dir / "UPPER.PNG") == R::Other,
              "watchroute.upper-png-no-asset");
    }
    fs::remove_all(dir, ec);
}

void TestDccSourcePublishing() {
    namespace fs = std::filesystem;
    const std::string root = Root();
    const fs::path native = fs::path(root) / "content" / "models" / "ship.ma";
    const fs::path published = fs::path(root) / "content" / "models" / "ship.gltf";
    Write(native.generic_string(), "Maya ASCII source");
    {
        editor::DccAsset resolved;
        std::string err;
        Check(editor::ResolveDccAsset(native.generic_string(), resolved, err) && resolved.linked &&
                  resolved.fromNative && resolved.document == native.generic_string() &&
                  resolved.published == published.generic_string(),
              "dcc.native-source-maps-to-gltf");
    }
    Write(published.generic_string(), "{\"asset\":{\"version\":\"2.0\"}}");
    {
        std::string err;
        Check(editor::LinkDccSource(published.generic_string(), native.generic_string(), err),
              "dcc.link-source-to-publication");
        editor::DccAsset resolved;
        Check(editor::ResolveDccAsset(published.generic_string(), resolved, err) &&
                  resolved.linked && resolved.document == native.generic_string(),
              "dcc.published-source-round-trip");
        Check(editor::HideAssetBrowserFile(published.generic_string() + ".dccsource"),
              "dcc.link-sidecar-hidden-from-browser");
        Check(editor::UnlinkDccSource(published.generic_string(), err), "dcc.unlink-source");
        Check(editor::ResolveDccAsset(published.generic_string(), resolved, err) &&
                  !resolved.linked && resolved.document == resolved.published,
              "dcc.unlinked-falls-back-to-published");
    }
    {
        std::string err;
        Check(editor::LinkDccSource(published.generic_string(), native.generic_string(), err),
              "dcc.relink-before-delete");
        editor::AssetDeletePlan plan;
        Check(editor::PlanAssetDelete(published.generic_string(), root, plan, err) &&
                  std::find(plan.also.begin(),
                            plan.also.end(),
                            published.generic_string() + ".dccsource") != plan.also.end(),
              "dcc.delete-removes-authoring-link");
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

void TestAssetRename() {
    namespace fs = std::filesystem;
    const std::string root = Root();
    const std::string scene = root + "/content/scenes/Before.tour";
    Write(scene, "scene");
    Write(scene + ".meta", std::string("guid=") + kGuidA + "\n");
    Write(scene + ".dccsource", "native");
    std::string out, err;
    Check(editor::RenameBrowserAsset(scene, root, "After.tour", out, err) &&
              out == root + "/content/scenes/After.tour",
          "rename.scene.succeeds");
    Check(fs::exists(out) && fs::exists(out + ".meta") && fs::exists(out + ".dccsource") &&
              !fs::exists(scene),
          "rename.scene.sidecars-follow");
    Check(!editor::RenameBrowserAsset(out, root, "../escape.tour", out, err),
          "rename.refuse.traversal");
    Check(!editor::RenameBrowserAsset(
              root + "/content/scenes/After.tour", root, "After.txt", out, err),
          "rename.refuse.extension");
    const std::string target = root + "/content/scenes/Taken.tour";
    Write(target, "existing");
    Check(!editor::RenameBrowserAsset(
              root + "/content/scenes/After.tour", root, "Taken.tour", out, err),
          "rename.refuse.collision");
    Write(root + "/content/scenes/Orphan.tour.meta", "orphan");
    Check(!editor::RenameBrowserAsset(
              root + "/content/scenes/After.tour", root, "Orphan.tour", out, err),
          "rename.refuse.orphan-sidecar");
    const std::string folder = root + "/content/models";
    Check(editor::RenameBrowserAsset(folder, root, "Renamed models", out, err) &&
              fs::is_directory(out),
          "rename.directory.succeeds");
    const std::string derived = out + "/foo.geometry";
    const std::string source = out + "/foo.gltf";
    Write(source, "{}");
    Write(source + ".meta",
          std::string("guid=") + kGuidB + "\nsource=foo.gltf\nstem=foo\n" +
              "geometry=foo.geometry " + kGuidC + " Geo\n");
    Write(derived, "data");
    Check(!editor::RenameBrowserAsset(derived, root, "bar.geometry", out, err),
          "rename.refuse.manifest-derived");
    Write(root + "/project.tourproj", "project");
    Check(!editor::RenameBrowserAsset(root + "/project.tourproj", root, "other.tourproj", out, err),
          "rename.refuse.project-marker");
    std::error_code ec;
    fs::remove_all(root, ec);
}

void TestStandaloneFile() {
    const std::string root = Root();
    const std::string file = root + "/content/bar.txt";
    Write(file, "hello");
    Write(file + ".meta", std::string("guid=") + kGuidA + "\nimporter=model\nversion=1\n");
    editor::AssetDeletePlan plan;
    std::string err;
    Check(editor::PlanAssetDelete(file, root, plan, err) && !plan.isDir && plan.entryCount == 1 &&
              plan.also.size() == 1 && plan.also[0] == file + ".meta",
          "ops.file.sidecar-rides-along");
    Check(editor::ExecuteAssetDelete(plan, err), "ops.file.executes");
    namespace fs = std::filesystem;
    std::error_code ec;
    Check(!fs::exists(fs::path(file), ec) && !fs::exists(fs::path(file + ".meta"), ec),
          "ops.file.gone");
    fs::remove_all(root, ec);
}

void TestRefusals() {
    const std::string root = Root();
    editor::AssetDeletePlan plan;
    std::string err;
    // Missing file.
    Check(!editor::PlanAssetDelete(root + "/content/nope.txt", root, plan, err),
          "ops.refuse.missing");
    // Outside the project.
    Check(!editor::PlanAssetDelete(
              (std::filesystem::temp_directory_path() / "x.txt").generic_string(), root, plan, err),
          "ops.refuse.outside");
    // Project root itself.
    Check(!editor::PlanAssetDelete(root, root, plan, err), "ops.refuse.root");
    // The project marker.
    Write(root + "/project.tourproj", "name=t\nversion=1\n");
    Check(!editor::PlanAssetDelete(root + "/project.tourproj", root, plan, err),
          "ops.refuse.marker");
    // The owned artifact cache (and its legacy scratch twin).
    Write(root + "/artifacts/cache.db", "x");
    {
        std::error_code cec;
        std::filesystem::create_directories(root + "/scratch", cec);
    }
    Write(root + "/scratch/old.txt", "x");
    Check(!editor::PlanAssetDelete(root + "/artifacts/cache.db", root, plan, err),
          "ops.refuse.artifacts");
    Check(!editor::PlanAssetDelete(root + "/scratch/old.txt", root, plan, err),
          "ops.refuse.scratch");
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

void TestDerivedSet() {
    const std::string root = Root();
    const std::string gltf = root + "/content/models/foo.gltf";
    Write(gltf, "{}");
    // The manifest's data-blob row is "geometry=" now (the pre-10/6
    // ".mesh" derived asset renamed — ".mesh" is the higher placeable
    // asset's name; a legacy "mesh=" row still parses, see ParseManifestLine).
    Write(std::string(gltf) + ".meta",
          std::string("guid=") + kGuidB + "\nsource=foo.gltf\nstem=foo\n" +
              "geometry=foo.geometry " + kGuidC + " FooGeometry\n" +
              "material.0=foo.mat0_Base.material " + kGuidD + " Base\n");
    Write(root + "/content/models/foo.geometry", "geometryblob");
    Write(root + "/content/models/foo.mat0_Base.material", "matblob");
    editor::AssetDeletePlan plan;
    std::string err;
    // A derived file alone refuses (the manifest would desync).
    Check(!editor::PlanAssetDelete(root + "/content/models/foo.geometry", root, plan, err) &&
              err.find("derived") != std::string::npos,
          "ops.derived.refuses-alone");
    // The source takes its derived set with it.
    Check(editor::PlanAssetDelete(gltf, root, plan, err) &&
              plan.also.size() == 3 // .meta + geometry + material
              && !plan.notes.empty(),
          "ops.derived.source-takes-set");
    Check(editor::ExecuteAssetDelete(plan, err), "ops.derived.executes");
    namespace fs = std::filesystem;
    std::error_code ec;
    Check(!fs::exists(fs::path(gltf), ec) &&
              !fs::exists(fs::path(root + "/content/models/foo.geometry"), ec),
          "ops.derived.gone");
    fs::remove_all(root, ec);
}

void TestDerivedSetLegacyMesh() {
    // The legacy manifest form ("mesh=<file>.mesh" rows, pre-10/6
    // derivations) still parses + plans: the blob delete refuses alone,
    // the source takes the derived set.
    const std::string root = Root();
    const std::string gltf = root + "/content/models/foo.gltf";
    Write(gltf, "{}");
    Write(std::string(gltf) + ".meta",
          std::string("guid=") + kGuidB + "\nsource=foo.gltf\nstem=foo\n" + "mesh=foo.mesh " +
              kGuidC + " FooMesh\n");
    Write(root + "/content/models/foo.mesh", "meshblob");
    editor::AssetDeletePlan plan;
    std::string err;
    Check(!editor::PlanAssetDelete(root + "/content/models/foo.mesh", root, plan, err),
          "ops.derived.legacy-mesh.refuses-alone");
    Check(editor::PlanAssetDelete(gltf, root, plan, err) && plan.also.size() == 2,
          "ops.derived.legacy-mesh.set");
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

void TestCookAssetAndDir() {
    const std::string root = Root();
    const std::string cook = root + "/content/scenes/main.gicook";
    Write(cook, std::string("guid=") + kGuidE + "\nname=main\n");
    Write(cook + ".meta", std::string("guid=") + kGuidE + "\nimporter=gicook\nversion=1\n");
    editor::AssetDeletePlan plan;
    std::string err;
    Check(editor::PlanAssetDelete(cook, root, plan, err) && plan.also.size() == 1 &&
              !plan.notes.empty() && plan.notes[0].find("blob") != std::string::npos,
          "ops.cook.blob-stays-noted");
    // Directories plan recursively (exactly the two files above —
    // the cook asset lives in content/scenes, outside this subtree).
    Write(root + "/content/models/a.txt", "a");
    Write(root + "/content/models/b.txt", "b");
    Check(editor::PlanAssetDelete(root + "/content/models", root, plan, err) && plan.isDir &&
              plan.entryCount == 2 && !plan.notes.empty(),
          "ops.dir.recursive");
    Check(editor::ExecuteAssetDelete(plan, err), "ops.dir.executes");
    namespace fs = std::filesystem;
    std::error_code ec;
    Check(!fs::exists(fs::path(root + "/content/models"), ec), "ops.dir.gone");
    fs::remove_all(root, ec);
}

void TestAssetBrowserSelectionClears() {
    std::string primary = "project/content/models/mesh.geometry";
    std::vector<std::string> selection = {primary, "project/content/models/other.geometry"};
    std::string anchor = primary;
    editor::ClearAssetBrowserSelection(primary, selection, anchor);
    Check(primary.empty() && selection.empty() && anchor.empty(),
          "browser.navigation.clears-multi-selection");
}

void TestVirtualFolderLocation() {
    const std::string root = "project";
    Check(editor::AssetBrowserAtProjectRoot(root, root), "browser.root.is-valid");
    Check(!editor::AssetBrowserAtProjectRoot(root, root + "/content"), "browser.content.not-root");
    Check(!editor::AssetBrowserAtProjectRoot("", ""), "browser.no-project.not-root");

    Check(editor::ShowAssetBrowserCollectionFolders(root, root, false), "browser.virtual.root");
    Check(!editor::ShowAssetBrowserCollectionFolders(root, root + "/content", false),
          "browser.virtual.content-hidden");
    Check(!editor::ShowAssetBrowserCollectionFolders(root, root + "/content/models", false),
          "browser.virtual.nested-hidden");
    Check(!editor::ShowAssetBrowserCollectionFolders(root, root, true),
          "browser.virtual.gltf-expanded-hidden");
}

void TestAssetBrowserHiddenArtifacts() {
    using editor::HideAssetBrowserFile;
    Check(HideAssetBrowserFile("content/sky.cubemap"), "browser.hidden.cubemap");
    Check(HideAssetBrowserFile("content/sky.CUBEMAP"), "browser.hidden.cubemap-case-insensitive");
    Check(HideAssetBrowserFile("content/main.gicook"), "browser.hidden.gicook");
    Check(HideAssetBrowserFile("content/captures.CUBEMANIFEST"), "browser.hidden.cubemanifest");
    Check(HideAssetBrowserFile("content/legacy.bin", "cubemap"), "browser.hidden.db-kind-cubemap");
    Check(HideAssetBrowserFile("content/legacy.bin", "GICOOK"), "browser.hidden.db-kind-gicook");
    Check(HideAssetBrowserFile("content/oak.material.png"), "browser.hidden.material-thumbnail");
    Check(HideAssetBrowserFile("content/ROCK.MATERIAL.PNG"),
          "browser.hidden.material-thumbnail-case");
    Check(!HideAssetBrowserFile("content/oak.material"), "browser.visible.material");
    Check(!HideAssetBrowserFile("content/oak.material.base.png"), "browser.visible.material-base");
    Check(!HideAssetBrowserFile("content/scene.tour"), "browser.visible.tour");
    Check(!HideAssetBrowserFile("content/readme.txt"), "browser.visible.text");
    Check(!HideAssetBrowserFile("content/scene.lmcook", "lmcook"), "browser.visible.lightmap-cook");
    Check(!HideAssetBrowserFile("content/scene.givolume", "givolume"), "browser.visible.givolume");
    Check(!HideAssetBrowserFile("content/sky.texture", "texture"), "browser.visible.texture");
}

void TestAssetInspectorFallback() {
    using editor::BrowserInspectorKind;
    using editor::ClassifyBrowserInspector;
    using editor::ReadBrowserFilePreview;
    Check(ClassifyBrowserInspector("foo.GICOOK") == BrowserInspectorKind::GiCook,
          "inspector.gicook");
    Check(ClassifyBrowserInspector("foo.LMCOOK") == BrowserInspectorKind::LmCook,
          "inspector.lmcook");
    Check(ClassifyBrowserInspector("foo.CUBEMAP") == BrowserInspectorKind::Cubemap,
          "inspector.cubemap");
    Check(ClassifyBrowserInspector("foo.GIVOLUME") == BrowserInspectorKind::Givolume,
          "inspector.givolume");
    Check(ClassifyBrowserInspector("old.MESH") == BrowserInspectorKind::Geometry,
          "inspector.legacy-mesh");
    for (const char* path : {"walk.anim", "walk.ANIM", "walk.tourAnim", "walk.TOURANIM"})
        Check(ClassifyBrowserInspector(path) == BrowserInspectorKind::AnimationClip,
              "inspector.animation-clip");
    Check(ClassifyBrowserInspector("notes.TXT") == BrowserInspectorKind::Generic,
          "inspector.generic-text");
    Check(ClassifyBrowserInspector("photo.PNG") == BrowserInspectorKind::TextureSource,
          "inspector.image-source");

    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "tourmaline_inspector";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    Check(ReadBrowserFilePreview(dir).isDirectory, "inspector.directory");
    Write((dir / "note.txt").string(), "hello\nworld");
    const auto text = ReadBrowserFilePreview(dir / "note.txt");
    Check(text.readOk && text.isText && text.text == "hello\nworld", "inspector.text");
    Write((dir / "binary.dat").string(), std::string("a\0b", 3));
    const auto binary = ReadBrowserFilePreview(dir / "binary.dat");
    Check(binary.readOk && !binary.isText && binary.fileSize == 3, "inspector.binary");
    Write((dir / "large.txt").string(), "abcde");
    const auto capped = ReadBrowserFilePreview(dir / "large.txt", 3);
    Check(capped.isText && capped.truncated && capped.text == "abc", "inspector.bounded");
    Write((dir / "unicode.txt").string(), "\xE2\x82\xAC hello");
    const auto unicode = ReadBrowserFilePreview(dir / "unicode.txt", 2);
    Check(unicode.isText && unicode.text.empty() && unicode.truncated, "inspector.utf8-cutoff");
    Check(!ReadBrowserFilePreview(dir / "not-here.txt").readOk, "inspector.missing");
    fs::remove_all(dir, ec);
}

void TestPickBounds() {
    editor::picking::PickBounds blocks;
    std::vector<uint32_t> hits;
    unsigned tested = 0;
    auto gather = [&](float x) {
        hits.clear();
        tested = 0;
        auto touches = [x](const tour::Aabb& b) { return b.mn.x <= x && x <= b.mx.x; };
        blocks.ForEachCandidate(touches, [&](const auto& entry) {
            ++tested;
            if (touches(entry.bounds))
                hits.push_back(entry.node);
        });
    };
    gather(0);
    Check(!tested, "pick.empty-index");
    auto item = [](uint32_t node, float x) {
        return editor::picking::PickBounds::Entry{node, 0, {{x, 0.f, 0.f}, {x + 1.f, 1.f, 1.f}}};
    };
    // Two coincident hits, a different mesh grazing the edge, a partial
    // last block, and enough distant blocks to verify rejection.
    blocks.Rebuild(259, [&](auto& rows) {
        for (uint32_t i = 0; i < 259; ++i)
            rows.push_back(item(300 - i, i == 15 || i == 258 ? 0.f : i == 127 ? 1.f : 1000.f));
    });
    gather(1.f);
    Check(hits == std::vector<uint32_t>{285, 173, 42} && tested < 259, "pick.order-and-tail");
    gather(-1.f);
    Check(!tested, "pick.skip-disjoint-blocks");
    std::vector<uint32_t> draws;
    blocks.Rebuild(36, [&](auto& rows) {
        for (uint32_t i = 0; i < 36; ++i) {
            auto row = item(4, i == 16 || i == 20 || i == 34 ? .5f : 20.f);
            row.item = i * 2;
            if (i == 20)
                row.bounds.mx.z = row.bounds.mn.z = -1.f;
            rows.push_back(row);
        }
    });
    blocks.ClipDraws(glm::mat4(1), draws);
    Check(draws == std::vector<uint32_t>{32, 68}, "helpers.clip.repeated-node-and-tail");
    auto moved = glm::mat4(1.f);
    moved[3].x = -100.f;
    blocks.ClipDraws(moved, draws);
    Check(draws.empty(), "helpers.clip.camera-change-clears-list");
    blocks.ClipDraws(glm::mat4(1), draws, moved);
    Check(draws.empty(), "helpers.clip.primary-outside");
    blocks.ClipDraws(glm::mat4(1), draws, glm::mat4(1));
    Check(draws == std::vector<uint32_t>{32, 68}, "helpers.clip.primary-changed");
    blocks.ClipDraws(moved, draws, glm::mat4(1));
    Check(draws.empty(), "helpers.clip.shared-primary-different-helper");
    blocks.Rebuild(1, [&](auto& rows) {
        auto row = item(42, .25f);
        row.item = 17;
        rows.push_back(row);
    });
    blocks.ClipDraws(glm::mat4(1), draws, glm::mat4(1));
    Check(draws == std::vector<uint32_t>{17}, "helpers.clip.invalidate-primary-on-rebuild");
    blocks.Rebuild(1, [&](auto& rows) { rows.push_back(item(7, -3.f)); });
    gather(1.f);
    Check(!tested, "pick.rebuild-discards-old-bounds");
    gather(-3.f);
    Check(hits == std::vector<uint32_t>{7}, "pick.rebuild-new-bounds");

    using Index = editor::picking::PickBounds;
    Index::BoxQuery query{glm::mat4(1.f), {0, 0, 100, 100}, {100, 100}, 40000};
    std::vector<uint8_t> hidden(query.nodeCount);
    const auto box = [](uint32_t node) {
        return Index::Entry{node, 0, {{-.25f, -.5f, .2f}, {.25f, .5f, .8f}}};
    };
    blocks.Rebuild(4, [&](auto& rows) {
        for (auto node : {5u, 3u, 5u, 9u})
            rows.push_back(box(node));
    });
    unsigned visits = 0;
    const auto selected = [&]() {
        auto list = blocks.BoxNodes(query, hidden, [&](const auto& entry, bool inside) {
            ++visits;
            return inside && !hidden[entry.node];
        });
        return std::vector<uint32_t>(list.begin(), list.end());
    };
    Check(selected() == std::vector<uint32_t>{5, 3, 9}, "marquee.order-dedup");
    const auto count = visits;
    Check(selected().size() == 3 && visits == count, "marquee.stable-page-reuse");
    hidden[3] = 1;
    Check(selected() == std::vector<uint32_t>{5, 9} && visits > count, "marquee.hide-invalidation");
    hidden[3] = 0;
    query.pixels.z = 15;
    Check(selected().empty(), "marquee.rectangle-invalidation");
    query.pixels.z = 100;
    Check(selected().size() == 3, "marquee.restored-rectangle");
    query.extent.x = 500;
    Check(selected().empty(), "marquee.extent-invalidation");
    query.extent.x = 100;
    Check(selected().size() == 3, "marquee.restored-extent");
    query.viewProj[3].z = 1.f;
    Check(selected().empty(), "marquee.camera-invalidation");
    query.viewProj = glm::mat4(1.f);
    Check(selected().size() == 3, "marquee.restored-camera");
    query.main = glm::mat4(1);
    (*query.main)[3].x = 10.f;
    Check(selected().empty(), "marquee.helpers-main");
    query.main.reset();
    Check(selected().size() == 3, "marquee.helpers-all");
    blocks.Rebuild(33002, [&](auto& rows) {
        for (uint32_t n = 33001; n > 0; --n)
            rows.push_back(box(n));
        rows.push_back(box(5500));
    });
    // The test callback above counts visits on one block. The parallel
    // case has no mutable shared state.
    auto ordered = blocks.BoxNodes(query, hidden, [](const auto&, bool inside) { return inside; });
    bool correct = ordered.size() == 33001;
    for (size_t i = 0; i < ordered.size(); ++i)
        correct &= ordered[i] == 33001 - i;
    Check(correct, "marquee.parallel-rebuild-stable-order-and-partial-block");
    blocks.Rebuild(0, [](auto&) {});
    Check(selected().empty(), "marquee.empty-after-rebuild");
}

void TestMeshletPicks() {
    smvk::CookedMeshlets mesh;
    mesh.meshlets.resize(2);
    mesh.triangles = {0, 1, 2, 2, 0, 1};
    mesh.vertices = {0, 1, 2, 4, 5, 3};
    mesh.maxLocalVertex = 5;
    for (uint32_t i = 0; i < 2; ++i) {
        auto& m = mesh.meshlets[i];
        m.vertexOffset = m.triangleOffset = 3 * i;
        m.vertexCount = 3;
        m.triangleCount = 1;
        m.boundCenter = {20.f * i, 0.f, 0.f};
        m.boundRadius = 1.f;
    }
    glm::mat4 model(1.f);
    model[0].x = -2.f;
    model[1].x = 1.f;
    model[3].x = 50.f;
    std::vector<uint32_t> indices;
    auto visit = [&] {
        indices.clear();
        return editor::picking::VisitMeshlets(
            mesh,
            6,
            6,
            model,
            [](const tour::Aabb& box) {
                // In the second sphere's sheared projection. Using the largest
                // axis scale alone would miss this grazing ray.
                return box.mn.x <= 12.2f && box.mx.x >= 12.2f;
            },
            [&](uint32_t a, uint32_t b, uint32_t c) { indices.insert(indices.end(), {a, b, c}); });
    };
    Check(visit() && indices == std::vector<uint32_t>{3, 4, 5}, "pick.meshlets.shear.and.remap");
    mesh.meshlets[0].boundRadius = 0;
    Check(visit() && indices.size() == 6, "pick.meshlets.no.valid.bound");
    mesh.triangles[3] = 3;
    Check(!visit(), "pick.meshlets.invalid.local.index");
    mesh.triangles[3] = 2;
    mesh.vertices[3] = 6;
    Check(!visit(), "pick.meshlets.invalid.vertex");
    mesh.vertices[3] = 4;
    mesh.meshlets[1].triangleOffset = 0;
    Check(!visit(), "pick.meshlets.invalid.offset");
    mesh.meshlets[1].triangleOffset = 3;
    mesh.meshlets[1].vertexOffset = UINT32_MAX;
    Check(!visit(), "pick.meshlets.invalid.range");
    mesh.meshlets.pop_back();
    Check(!visit(), "pick.meshlets.partial");
}

void TestOutlinerRows() {
    tour::TransformHierarchy scene;
    const auto node = [&](int p, int depth, const char* name) {
        const int n = tour::addNode(scene, p, depth, false);
        tour::setNodeName(scene, n, name, false);
        return uint32_t(n);
    };
    const auto root = node(-1, 0, "node0");
    const auto group = node(root, 1, "Island:Forest");
    const auto child = node(group, 2, "Oak");
    const auto sibling = node(root, 1, "Grass");
    const auto other = node(-1, 0, "Tools");
    editor::OutlinerRows rows;
    using Order = std::vector<uint32_t>;
    rows.update(scene, 0, {}, {}, "", UINT32_MAX);
    Check(rows.order == Order{root, other}, "outliner.collapsed");
    rows.update(scene, 0, {}, {}, "", group);
    Check(rows.order == Order{root, group, sibling, other}, "outliner.reveal.only.parents");
    rows.update(scene, 0, {}, {}, "", child);
    Check(rows.order == Order{root, group, child, sibling, other}, "outliner.reveal.deep");
    std::string scratch;
    Check(editor::OutlinerName(scene, root, scratch) == ":node0" &&
              editor::OutlinerName(scene, group, scratch) == "Island:Forest" &&
              tour::getNodeName(scene, int(root)) == "node0",
          "outliner.display.namespace");
    rows.update(scene, 0, {}, {}, ":O", UINT32_MAX);
    Check(rows.order == Order{child}, "outliner.namespace.search");
    rows.invalidate();
    rows.update(scene, 0, {}, {group}, "oak", UINT32_MAX);
    Check(rows.order.empty(), "outliner.disabled.subtree");
    rows.update(scene, 0, {sibling}, {group}, "", UINT32_MAX);
    Check(rows.order == Order{root, group, other}, "outliner.disabled.placeholder");
    rows.setOpen(scene, group, false);
    rows.update(scene, 0, {}, {}, "", UINT32_MAX);
    Check(rows.order == Order{root, group, sibling, other}, "outliner.collapse");
    tour::setNodeName(scene, int(group), "Island:Birch", false);
    rows.update(scene, 0, {}, {}, "birch", UINT32_MAX);
    tour::setNodeName(scene, int(group), "Island:Pine", false);
    rows.update(scene, 0, {}, {}, "birch", UINT32_MAX);
    Check(rows.order.empty(), "outliner.rename.invalidates.search");
    for (int i = 0; i < 2050; ++i)
        node(-1, 0, "prefab:Stone");
    rows.update(scene, 0, {}, {}, "stone", UINT32_MAX, std::chrono::milliseconds(0));
    Check(rows.searching() && !rows.order.empty(), "outliner.partial");
    rows.update(scene, 0, {}, {}, "pine", UINT32_MAX, std::chrono::seconds(1));
    Check(!rows.searching() && rows.order == Order{group}, "outliner.cancel.partial.search");
}

void TestLiveBakedPreviewRouting() {
    enum class Mode { Lit, Baked, Unlit, MatCap, Lods, Meshlets, Helper };
    const Mode normal[4] = {Mode::Lit, Mode::Unlit, Mode::Unlit, Mode::Unlit};
    const auto selected = [](const Mode* modes, int count, int active) {
        return editor::SelectLivePreviewViewport(
            count,
            active,
            [&](int vp) { return modes[vp]; },
            Mode::Lit,
            Mode::Baked,
            Mode::Unlit,
            Mode::MatCap,
            Mode::Lods,
            Mode::Meshlets);
    };
    Check(selected(normal, 1, 0) == 0, "preview.single.lit-hosts");
    Check(selected(normal, 4, 3) == 0, "preview.quad.lit-stays-in-0");
    const Mode activeBaked[4] = {Mode::Lit, Mode::Unlit, Mode::Baked, Mode::Unlit};
    Check(selected(activeBaked, 4, 2) == 2, "preview.quad.active-baked-hosts");
    Check(selected(activeBaked, 4, 1) == 2, "preview.quad.inactive-baked-stays-hosted");
    const Mode noLit[4] = {Mode::Unlit, Mode::Unlit, Mode::Unlit, Mode::Unlit};
    Check(selected(noLit, 1, 0) == 0, "preview.unlit-preserves-scene-terrain");
    Check(selected(noLit, 4, 2) == 0, "preview.unlit-helpers-do-not-take-over");
    const Mode noLitBaked[4] = {Mode::Unlit, Mode::Baked, Mode::Unlit, Mode::Unlit};
    Check(selected(noLitBaked, 4, 1) == 1, "preview.baked-without-lit-hosts");
    const Mode twoBaked[4] = {Mode::Baked, Mode::Baked, Mode::Unlit, Mode::Unlit};
    Check(selected(twoBaked, 4, 1) == 1, "preview.multiple-baked-prefers-active");
    const Mode sculpt[2] = {Mode::MatCap, Mode::Unlit};
    Check(selected(sculpt, 2, 1) == 0, "preview.matcap-keeps-landscape");
    const Mode bake[2] = {Mode::MatCap, Mode::Baked};
    Check(selected(bake, 2, 0) == 1, "preview.matcap-yields-to-baked");
    const Mode lods[2] = {Mode::Lods, Mode::Helper};
    Check(selected(lods, 2, 1) == 0, "preview.lods-keeps-landscape");
    const Mode lodBake[2] = {Mode::Lods, Mode::Baked};
    Check(selected(lodBake, 2, 0) == 1, "preview.lods-yields-to-baked");
    const Mode clusters[2] = {Mode::Lit, Mode::Meshlets};
    Check(selected(clusters, 2, 1) == 1, "preview.meshlets.uses-external-camera");
    const Mode both[2] = {Mode::Meshlets, Mode::Baked};
    Check(selected(both, 2, 0) == 0 && selected(both, 2, 1) == 1, "preview.debug.active-first");
    const Mode helper[2] = {Mode::Helper, Mode::Lods};
    Check(selected(helper, 2, 1) == -1, "preview.lods-helper-stays-lightweight");
    Check(selected(normal, 0, 0) == -1, "preview.zero-views");
}

void TestAssetCreationPaths() {
    namespace fs = std::filesystem;
    const fs::path root(Root());
    // AssetCreateDirectory canonicalizes its result (weakly_canonical).
    // The expectations must be canonicalized too: on hosts whose temp
    // path carries a short-name or symlink form (GitHub Windows runners
    // resolve RUNNER~1 -> runneradmin), the raw and canonical spellings
    // differ and every comparison would fail there while passing on
    // canonical-path dev machines.
    const fs::path content = fs::weakly_canonical(root / "content");
    const fs::path scenes = content / "scenes";
    const fs::path models = content / "models";
    Check(editor::AssetCreateDirectory(root, {}) == scenes.parent_path(), "create.default-content");
    Check(editor::AssetCreateDirectory(root, {}, "scenes") == scenes, "create.scene-default");
    Check(editor::AssetCreateDirectory(root, scenes) == scenes, "create.in-project");
    Check(editor::AssetCreateDirectory(root, root) == content, "create.project-root-fallback");
    Check(editor::AssetCreateDirectory(root, root.parent_path()) == content,
          "create.outside-fallback");
    const auto animation = editor::NewAnimationClipPath(scenes);
    Check(animation.extension() == ".anim", "create.animation-canonical");
    std::ofstream(animation) << "original";
    Check(editor::NewAnimationClipPath(scenes) != animation, "create.animation-unique");
    const fs::path first = editor::UniqueAssetCreatePath(scenes, "New Scene", ".tour");
    Check(first.filename() == "New Scene.tour", "create.first-scene");
    Write(first.generic_string(), "test");
    const fs::path second = editor::UniqueAssetCreatePath(scenes, "New Scene", ".tour");
    Check(second.filename() == "New Scene 2.tour", "create.unique-scene");
    Write((scenes / "New Scene 3.tour.meta").generic_string(), "x");
    Write(second.generic_string(), "test");
    const fs::path fourth = editor::UniqueAssetCreatePath(scenes, "New Scene", ".tour");
    Check(fourth.filename() == "New Scene 4.tour", "create.avoid-orphan-meta");
    const fs::path folder = editor::UniqueAssetCreatePath(models, "New Folder");
    Check(folder.filename() == "New Folder", "create.folder");
    std::error_code ec;
    const fs::path outside = fs::temp_directory_path(ec) / "tourmaline_creation_outside";
    fs::create_directories(outside, ec);
    const fs::path link = content / "escape";
    fs::create_directory_symlink(outside, link, ec);
    if (!ec)
        Check(editor::AssetCreateDirectory(root, link) == content,
              "create.symlink-escape-fallback");
    fs::remove(link, ec);
    fs::remove_all(outside, ec);
}

void TestHierarchyGesture() {
    tour::TransformHierarchy scene{};
    tour::RegionRegistry regions;
    auto& links = scene.hierarchy;
    const int root = tour::addNode(scene, -1, 0);
    const int source = tour::addNode(scene, root, 1);
    const int target = tour::addNode(scene, root, 1);
    auto add = [&](int p) { return uint32_t(tour::addNode(scene, p, links[p].level + 1)); };
    const auto a = add(source), b = add(source), c = add(source), d = add(source);
    const auto child = add(a), other = add(target);
    auto chain = [&](int p, std::initializer_list<uint32_t> order) {
        int n = links[p].firstChild;
        int tail = -1;
        for (auto k : order) {
            if (n != int(k) || links[k].parent != p)
                return false;
            tail = n;
            n = links[n].nextSibling;
        }
        return n == -1 && (tail < 0 || links[links[p].firstChild].lastSibling == tail);
    };
    tour::setNodeName(scene, a, "same");
    tour::setNodeName(scene, other, "same");
    scene.localTransform[source][3].x = 64.f;
    scene.localTransform[target][1] = {.25f, -2, 0, 0};
    scene.localTransform[target][3].y = 24.f;
    scene.localTransform[a][3].y = 6.f;
    tour::MarkAllRootsChanged(scene);
    tour::recalculateGlobalTransforms(scene);
    tour::MarkSubtreeStatic(scene, target);
    const auto before = scene.globalTransform[child];
    const auto original = scene.localTransform[a];
    {
        tour::TransformHierarchy editable;
        editor::ReserveAuthoringSlots(editable, scene);
        editable = scene;
        const auto* slots = editable.hierarchy.data();
        const auto* globals = editable.globalTransformDouble.data();
        const auto* names = editable.nodeNames.data();
        for (int i = 0; i < 64; ++i)
            tour::addNode(editable, root, 1);
        Check(slots == editable.hierarchy.data() &&
                  globals == editable.globalTransformDouble.data() &&
                  names == editable.nodeNames.data() && editable.nodeSlotBudget == 0,
              "editor copy keeps room for first edits without a runtime limit");
    }
    editor::HierarchyGesture gesture;
    const std::vector<uint32_t> selection{d, child, b, a, uint32_t(target)};
    Check(gesture.prepare(scene, regions, selection, target, target) && gesture.moves.size() == 3 &&
              gesture.selection == selection,
          "parent plans disjoint roots only");
    for (int pass = 0; pass < 2; ++pass) {
        gesture.apply(scene, target, true);
        Check(chain(source, {c}) && chain(target, {other, d, b, a}) && chain(a, {child}) &&
                  scene.globalTransform[child] == before && scene.staticNode[child] &&
                  tour::getNodeName(scene, a) == "same1",
              "parent preserves nested world pose, order, unique names and static cache");
        gesture.apply(scene, target, false);
        Check(chain(source, {a, b, c, d}) && chain(target, {other}) &&
                  scene.localTransform[a] == original && !scene.staticNode[child] &&
                  tour::getNodeName(scene, a) == "same",
              "undo restores adjacent roots, original positions and names exactly");
    }
    editor::HierarchyGesture group;
    Check(group.prepare(scene, regions, {other, d, a, child}, child, UINT32_MAX) &&
              group.parent == root && group.moves.size() == 3,
          "mixed group uses common ancestor");
    auto folder = add(root);
    group.apply(scene, folder, true);
    Check(chain(folder, {other, d, a}) && chain(target, {}) &&
              scene.globalTransform[child] == before && links[child].level == 3,
          "mixed group moves last child and keeps pose");
    group.apply(scene, folder, false);
    Check(chain(source, {a, b, c, d}) && chain(target, {other}) && chain(folder, {}),
          "undo restores all source lists");
    auto reject = [&](std::vector<uint32_t> nodes, uint32_t parent) {
        editor::HierarchyGesture cmd;
        return !cmd.prepare(scene, regions, nodes, nodes.back(), parent);
    };
    Check(reject({b, a, child}, child) && reject({a, a}, target) && reject({0, b}, target) &&
              reject({a, UINT32_MAX}, target),
          "invalid hierarchy plans are rejected as a unit");
    scene.localTransform[target][0] = glm::vec4(0);
    tour::MarkAllRootsChanged(scene);
    tour::recalculateGlobalTransforms(scene);
    Check(reject({b, a}, target), "singular destination rejected");
    regions.Register(scene, tour::MakeNodeHandle(scene, a), tour::RegionKind::PrefabInstance);
    Check(reject({b, a}, UINT32_MAX) && reject({child}, source),
          "group and parent respect immutable ownership boundaries");
    int deep = source;
    while (links[deep].level < tour::MAX_NODE_LEVEL - 1)
        deep = int(add(deep));
    Check(reject({uint32_t(deep)}, UINT32_MAX) && chain(target, {other}),
          "reject group exceeding maximum depth without edits");
}

} // namespace

int main() {
    TestHierarchyGesture();
    TestDccSourcePublishing();
    TestAssetCreationPaths();
    TestStandaloneFile();
    TestAssetRename();
    TestRefusals();
    TestDerivedSet();
    TestDerivedSetLegacyMesh();
    TestCookAssetAndDir();
    TestWatchRoutes();
    TestVirtualFolderLocation();
    TestAssetBrowserSelectionClears();
    TestAssetInspectorFallback();
    TestAssetBrowserHiddenArtifacts();
    TestLiveBakedPreviewRouting();
    TestPickBounds();
    TestMeshletPicks();
    TestOutlinerRows();
    std::cout << "checks=" << g_checks << " failures=" << g_failures << "\n";
    return g_failures == 0 ? 0 : 1;
}
