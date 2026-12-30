// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_presence.h"
#include "editor_world_notes.h"
#include "pak_tool.h"
#include <cassert>
#include <limits>

using namespace tour::notes;
using namespace std::chrono_literals;

int main() {
    // A standard cook has no data source for private review notes, even
    // when an adjacent authoring file exists.
    const auto temp = std::filesystem::current_path() /
                      ("world-notes-" +
                       std::to_string(editor::Presence::Clock::now().time_since_epoch().count()));
    assert(std::filesystem::create_directory(temp));
    const auto path = temp / "test_world_notes.tour.notes";
    const List source{{{.125f, -23.5f, 4.f}, 2, "Watch the \"bridge\".\nCafé \\ east"}};
    assert(save(path, source));
    auto staging = path;
    staging += ".tmp";
    std::ofstream(staging) << "reserved";
    assert(!save(path, {}));
    assert(std::filesystem::file_size(staging) == 8);
    std::filesystem::remove(staging);
    paktool::PakArgs release;
    release.tour = (temp / "test_world_notes.tour").string();
    assert(release.candidateNotes.empty());
    List loaded;
    assert(load(path, loaded));
    assert(loaded.size() == 1 && loaded[0].point == source[0].point && loaded[0].kind == 2 &&
           loaded[0].text == source[0].text);
    assert(!save(path, {{{}, 1, "   "}}));
    assert(load(path, loaded) && loaded.size() == 1);
    // The TCP controller and the panel must never address different notes
    // at the same ordinal. Preserve the local draft even on a failed commit.
    editor::ReviewNotes doc;
    doc.bind(path.string(), {2, 3, 4});
    assert(doc.list == source && doc.point == glm::vec3(2, 3, 4) && !doc.dirty());
    auto before = doc.revision;
    doc.select(0, {});
    assert(!doc.dirty());
    ++doc.point.y;
    assert(doc.dirty());
    doc.select(0, {});
    doc.text[0] = 'X';
    assert(doc.dirty());
    Note second{{1, 2, 3}, 1, "Camp"};
    assert(save(path, {second}));
    assert(std::string_view(doc.commit(before, 0, &source[0])) == "notes_changed");
    assert(doc.dirty() && doc.conflict && doc.list == source && doc.revision == before);
    assert(load(path, loaded) && loaded.front() == second);
    doc.bind(path.string(), {}, true);
    assert(!doc.conflict && !doc.dirty() && doc.revision != before);
    assert(std::string_view(doc.commit(before, 0, nullptr)) == "stale_notes");
    assert(!doc.commit(doc.revision, -1, &source[0]));
    assert(!doc.commit(doc.revision, 1, &second));
    before = doc.revision;
    assert(!doc.commit(before, 0, nullptr));
    assert(std::string_view(doc.commit(before, 0, nullptr)) == "stale_notes");
    assert(doc.list.size() == 1 && doc.list.front() == second);
    assert(!doc.commit(doc.revision, 0, &source[0]));
    assert(load(path, loaded) && loaded == source);
    std::filesystem::remove(path);
    assert(std::string_view(doc.commit(doc.revision, 0, nullptr)) == "notes_changed");
    assert(!std::filesystem::exists(path));
    doc.bind(path.string(), {}, true);
    assert(!doc.commit(doc.revision, -1, &source[0]));
    std::filesystem::remove(path);
    for (const char* bad : {"\x80", "\xED\xA0\x80", "\xF4\x90\x80\x80", "a\x01", "\xC0\x80"})
        assert(!(Note{{}, 0, bad}.valid()));
    std::filesystem::remove(temp);
    for (const char* bad : {"WorldNotes1 257",
                            "WorldNotes1 1 1 2 3 4 \"bad\"",
                            "WorldNotes1 1 1 2 3 0 \"open",
                            "WorldNotes1 0 trailing",
                            "WorldNotes1 1 1 2 nan 0 \"bad\""}) {
        std::istringstream input(bad);
        assert(!parse(input, loaded));
        assert(loaded.size() == 1 && loaded.front().text == source.front().text);
    }
    assert(!(Note{{}, 0, std::string(maxText + 1, 'a')}.valid()));
    assert(!(Note{{std::numeric_limits<float>::infinity(), 0, 0}, 0, "X"}.valid()));

    View view{glm::mat4(1), {20, 40}, {640, 480}};
    const auto center = view.project({0, 0, .5f});
    assert(center && center->x == 340 && center->y == 280);
    assert(!view.project({0, 0, -.01f}) && !view.project({0, 0, 1.01f}));
    assert(!view.project({1.01f, 0, .5f}));
    auto behind = view;
    behind.matrix[3][3] = -1;
    assert(!behind.project({0, 0, .5f}));

    editor::Presence presence;
    auto time = editor::Presence::Clock::now();
    for (unsigned i = 1; i <= 9; ++i)
        presence.mark(1, i, {0, 0, .5f}, time + i * 1ms);
    presence.mark(1, 2, {.5f, 0, .5f});
    int count = 0;
    for (auto& p : presence.pointers) {
        assert(p.session != 1);
        if (p.session == 2) {
            assert(p.point.x == .5f);
            ++count;
        }
    }
    assert(count == 1 && presence.labelOpacity(0) == 1 && presence.labelOpacity(120) == 1 &&
           presence.labelOpacity(200) == .5f && presence.labelOpacity(240) == 0);
    presence.mark(2, 40, {0, 0, .5f});
    assert(std::count_if(presence.pointers.begin(), presence.pointers.end(), [](auto& p) {
               return p.session != 0;
           }) == 1);

    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {800, 600};
    unsigned char* pixels;
    int w, h;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
    ImGui::NewFrame();
    auto& dl = *ImGui::GetBackgroundDrawList();
    const List visible{{{0, 0, .5f}, 1, "Find the crossing"}};
    Reading reading;
    draw(dl, view, visible, {0, 0}, reading);
    assert(reading.index == limit);
    const int marker = dl.VtxBuffer.Size;
    draw(dl, view, visible, *center, reading);
    assert(reading.index == 0);
    assert(marker > 0 && dl.VtxBuffer.Size > 2 * marker);
    const int dialog = dl.VtxBuffer.Size;
    presence.draw(dl, view, 1, {});
    assert(dl.VtxBuffer.Size == dialog);
    presence.mark(2, 40, {0, 0, .5f}, time - 60s);
    presence.draw(dl, view, 2, {0, 0, 500});
    const int dot = dl.VtxBuffer.Size - dialog;
    assert(dot > 0);
    presence.draw(dl, view, 2, {});
    assert(dl.VtxBuffer.Size > dialog + 2 * dot);
    ImGui::Render();
    ImGui::DestroyContext();
}
