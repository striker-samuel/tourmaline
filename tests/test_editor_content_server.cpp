// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// CPU-only content-server routing and live watcher regression tests.
#include "editor_asset_index.h"
#include "editor_asset_picker.h"
#include "editor_content_server.h"
#include "editor_hot_reload_targets.h"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {
namespace fs = std::filesystem;
using Event = smvk::FileWatcher::Event;
using Route = editor::WatchRoute;
using Server = editor::EditorContentServer;
int failures = 0;
void Check(bool ok, const char* label) {
    std::cout << (ok ? "PASS " : "FAIL ") << label << '\n';
    if (!ok)
        ++failures;
}
void Write(const fs::path& path, const char* bytes) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << bytes;
}
bool Await(Server& server, const fs::path& expected, Route route, uint64_t version = 0) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (std::chrono::steady_clock::now() < until) {
        const auto batch = server.Poll(50);
        for (const auto& change : batch.changes)
            if (change.path == expected.lexically_normal().generic_string() &&
                change.route == route && change.version == version)
                return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    return false;
}
void TestRouting(const fs::path& root) {
    const fs::path image = root / "content" / "brick.PNG";
    Write(root / "content" / "brick.texture", "texture");
    const std::vector<smvk::FileWatcher::Change> raw = {
        {(root / "content" / "scene.GLB").generic_string(), Event::Added},
        {(root / "content" / "scene.GLB").generic_string(), Event::Modified},
        {(root / "content" / "scene.gltf.meta").generic_string(), Event::Modified},
        {(root / "content" / "scene.tour").generic_string(), Event::Modified},
        {image.generic_string(), Event::Modified},
        {(root / "content" / "missing.png").generic_string(), Event::Removed}};
    const auto changes = Server::RouteChanges(raw);
    Check(changes.size() == 5, "duplicate paths coalesced");
    auto Has = [&](const fs::path& p, Route r, Event e) {
        for (const auto& change : changes)
            if (change.path == p.generic_string() && change.route == r && change.event == e)
                return true;
        return false;
    };
    Check(Has(root / "content" / "scene.GLB", Route::GltfSource, Event::Modified),
          "mesh source / latest event");
    Check(Has(root / "content" / "scene.gltf.meta", Route::MetaSidecar, Event::Modified),
          "identity sidecar");
    Check(Has(root / "content" / "scene.tour", Route::TourDoc, Event::Modified),
          "tour routed, not auto-replayed");
    Check(Has(image, Route::TextureSource, Event::Modified), "image beside texture asset");
    Check(Has(root / "content" / "missing.png", Route::Removed, Event::Removed),
          "removed route wins");
}
void TestBindingTargets(const fs::path& root) {
    const std::string src = (root / "content" / "ship.gltf").generic_string();
    const std::string blob = (root / "content" / "ship.geometry").generic_string();
    Check(editor::IsPublishedMeshBound(src, blob),
          "published glTF matches bound geometry artifact");
    Check(editor::IsPublishedMeshBound(src, src), "published glTF matches direct source binding");
    Check(
        !editor::IsPublishedMeshBound(src, (root / "content" / "other.geometry").generic_string()),
        "unrelated scene binding not reloaded");
    Check(editor::IsPublishedMeshBound((root / "content" / "ship.obj").generic_string(), blob),
          "OBJ and glTF use the same derived geometry binding");
}

void TestRegistryView(const fs::path& root) {
    using namespace editor::picker;
    Check(nameOf("content/audio/Bells.wav") == "Bells" && nameOf("Oak.003") == "Oak.003" &&
              nameOf("content/props/Steel.003.texture") == "Steel.003",
          "picker captions hide source addresses without damaging numbered names");
    std::vector<Item> choices{{"Bells", "content/tower/Bells.wav", {}},
                              {"Oak", "content/forest/Oak.wav", {}},
                              {"Bells", "content/door/Bells.wav", {}}};
    sortItems(choices);
    Check(choices[0].context.starts_with("door") && choices[1].context.starts_with("tower") &&
              choices[0].value != choices[1].value && choices[2].context.empty(),
          "same display name keeps separate picks and short distinguishing labels");
    Check(matches(choices[0], "BeLL") && matches(choices[1], "Tower") &&
              !matches(choices[1], "content/") && !matches(choices[0], ".wav"),
          "search matches captions and disambiguators only");
    smvk::cache::AssetDatabase first, second;
    editor::AssetBrowserIndex index;
    std::string err;
    const auto registry = (root / ".tourmaline").generic_string();
    Check(first.Open(registry, root.generic_string(), err) &&
              second.Open(registry, root.generic_string(), err),
          "two registry clients");
    const auto asset = root / "content" / "stone.texture";
    Write(asset, "stone");
    const auto path = asset.generic_string();
    const auto guid = std::string(32, 'a');
    Check(index.refresh(first) && !index.refresh(first), "idle frames reuse browser index");
    Check(first.AdoptFile(path, guid, "texture", err) && index.refresh(first) &&
              index.textures.size() == 1 && index.textures[0].name == "stone.texture" &&
              index.guidByAbs.contains(path) && index.nameByGuid.at(guid) == "stone",
          "local adoption reaches browser and material picker");
    Check(first.AdoptFile(path, guid, "texture", err) && !index.refresh(first),
          "unchanged adoption keeps snapshot");
    auto moved = root / "content" / "new.gi";
    Write(moved, "bake");
    Check(second.AdoptFile(moved.generic_string(), guid, "gi", err) && index.refresh(first) &&
              index.textures.empty() && index.collections.size() == 1 &&
              !index.guidByAbs.contains(path) && index.guidByAbs.contains(moved.generic_string()),
          "external commit replaces old lookup and collection");
    first.Close();
    index.refresh(first);
    Check(index.guidByAbs.empty() && index.collections.empty(), "closed registry releases index");
}

void TestLive(const fs::path& root) {
    const fs::path source = root / "content" / "models" / "fresh.gltf";
    std::error_code ec;
    fs::create_directories(source.parent_path(), ec);
    Server server;
    std::string err;
    Check(server.Start(root.generic_string(), err), "start content server");
    Check(server.Running(), "watcher running");
    // The native watcher thread may still be arming recursive roots.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    Write(source, "{}");
    Check(Await(server, source, Route::GltfSource), "new source delivered as typed change");
    const auto prefab = root / "content" / "actor.tour";
    Write(prefab, "prefab");
    Check(Await(server, prefab, Route::TourDoc, editor::AssetUpdates::revision("prefab")),
          "prefab update carries its revision for self-save suppression");
    const auto clip = root / "content" / "hero.anim";
    const auto derived = root / "content" / "hero.anim.0.anim";
    Check(Server::RouteChanges({{derived.generic_string(), Event::Modified}}).empty(),
          "derived animation remains silent");
    Write(clip.generic_string() + ".meta", "guid=cccccccccccccccccccccccccccccccc");
    Write(clip, "clip");
    Check(Await(server, clip, Route::AnimationSource, editor::AssetUpdates::revision("clip")),
          "standalone clip update delivered");
    const auto graph = root / "content" / "idle.statemachine";
    Write(graph, "statemachine 1");
    Check(
        Await(server, graph, Route::GraphSource, editor::AssetUpdates::revision("statemachine 1")),
        "graph update delivered");
    const auto effect = root / "content" / "dust.tourfx";
    Write(effect, "tourfx 2");
    Check(Await(server, effect, Route::GraphSource, editor::AssetUpdates::revision("tourfx 2")),
          "particle file update delivered");
    server.Stop();
    Check(!server.Running(), "stop releases watcher");
    Check(server.Poll().changes.empty(), "stopped server is silent");
    Check(!server.Start("", err), "empty project root rejected");
    Check(!server.Running(), "failed start remains stopped");
}
} // namespace

int main() {
    const fs::path root =
        fs::temp_directory_path() /
        ("tourmaline_editor_content_server_" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code ec;
    fs::create_directories(root, ec);
    TestRouting(root);
    TestBindingTargets(root);
    TestRegistryView(root);
    // Only directories inside the explicit project root should be filtered.
    TestLive(root / "out" / "nested-project");
    fs::remove_all(root, ec);
    return failures ? 1 : 0;
}
