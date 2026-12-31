// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "../editor/src/editor_level_preview.h"
#include <SQLiteCpp/SQLiteCpp.h>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <world_repository.h>

namespace {
using namespace tour::authoring;
namespace fs = std::filesystem;
int checks = 0;
void check(bool value, const char* why) {
    if (!value)
        throw std::runtime_error(why);
    ++checks;
}
std::string id(int n) {
    auto s = std::to_string(n);
    return std::string(32 - s.size(), '0') + s;
}
const Level level{id(21), id(22), 0xc000000000000012ULL};
constexpr Scope B{0, 0};
void registry(const fs::path& project) {
    const auto dir = project / ".tourmaline";
    fs::create_directory(dir);
    std::ofstream(project / "project.tourproj") << "guid=" << level.project << "\n";
    {
        SQLite::Database index(dir / "assets.db", SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
        index.exec("CREATE TABLE assets(guid,path,kind,size,mtime);"
                   "CREATE TABLE content_ids(guid,path,kind,active);"
                   "INSERT INTO assets VALUES('" +
                   id(7) +
                   "','content/a.gltf','model',123,42);"
                   "INSERT INTO content_ids VALUES('" +
                   id(8) + "','content/b.gltf','model',0)");
        const auto inspect = [&] {
            return ReadRegistryAssets(
                project.string(), level.project, {id(9), id(7), id(8), id(7)});
        };
        namespace review = editor::level_review;
        fs::create_directory(project / "content");
        const auto model = project / "content" / "a.gltf";
        auto save = [&](const std::string& data) {
            std::ofstream(model, std::ios::binary) << data;
            const auto time = std::chrono::duration_cast<std::chrono::seconds>(
                                  fs::last_write_time(model).time_since_epoch())
                                  .count();
            index.exec("UPDATE assets SET mtime=" + std::to_string(time) +
                       ",size=" + std::to_string(data.size()));
            return inspect()[1].state;
        };
        auto state = save(R"({"asset":{"version":"2.0"},"meshes":[{},{}],"nodes":[{}]})");
        Notice event{1, Policy::Notify, {state, {}, {{B, 1}}}};
        auto prepare = [&](Notice n, const review::Inbox& last, int64_t click = 0) {
            return review::Prepare(project.string(), level.project, {n}, last, click);
        };
        auto before = prepare(event, {});
        check(!before.at(id(7)).preview && before.at(id(7)).issue.empty(),
              "notify never reads a source");
        auto manual = prepare(event, before, 1);
        auto original = manual.at(id(7)).preview;
        check(original && original->summary.starts_with("2 meshes"),
              "explicit glTF header inspection");
        event.policy = Policy::Refresh;
        event.id = 2;
        event.event.state = save("invalid JSON");
        auto broken = prepare(event, manual);
        check(!broken.at(id(7)).issue.empty() && broken.at(id(7)).preview == original,
              "preserve previous valid preview");
        event.id = 3;
        event.event.state = save(R"({"asset":{"version":"2.0"},"meshes":[{}]})");
        auto changed = prepare(event, broken);
        auto updated = changed.at(id(7)).preview;
        check(updated && updated != original && updated->summary.starts_with("1 mesh "),
              "automatic read-only preview");
        auto superseded = event;
        superseded.id = 1;
        superseded.event.state = state;
        auto grouped =
            review::Prepare(project.string(), level.project, {superseded, event}, changed, 1);
        check(grouped.at(id(7)).newest == 3 && grouped.at(id(7)).preview == updated,
              "stale manual selection cannot supersede a newer preview");
        auto stale = prepare(superseded, changed);
        check(!stale.at(id(7)).issue.empty() && stale.at(id(7)).preview == updated,
              "cannot mix registry versions");
        index.exec("UPDATE assets SET path='content/../project.tourproj'");
        event.event.state = inspect()[1].state;
        auto outside = prepare(event, changed);
        check(outside.at(id(7)).issue == "Source is outside project content." &&
                  outside.at(id(7)).preview == updated,
              "reject escape outside content");
        fs::remove(model);
        fs::remove(project / "content");
    }
}
} // namespace

int main() {
    const auto dir = fs::temp_directory_path() /
                     ("tour-level-preview-" +
                      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    if (!fs::create_directory(dir))
        return 1;
    int result = 0;
    try {
        registry(dir);
        std::cout << checks << " preview checks passed\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        result = 1;
    }
    fs::remove_all(dir);
    return result;
}
