// SPDX-License-Identifier: MIT
#include "editor_app.h"
#include "editor_pose_journal.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>

namespace editor {
namespace {
namespace fs = std::filesystem;

// A local, single-producer journal of completed gestures. No command text,
// file references or controllable output paths cross this boundary.
using pose::Header;
using pose::MaxRoots;
using pose::Row;
using pose::Version;
static_assert(sizeof(glm::mat4) == 64);

uint64_t PoseIdentity(const tour::TransformHierarchy& scene) {
    // Match identical source copies only. Never resolve a raw index in a
    // different topology, even when both projects have the same file names.
    uint64_t id = 14695981039346656037ull;
    auto mix = [&](const void* data, size_t n) {
        const auto* b = static_cast<const unsigned char*>(data);
        for (size_t j = 0; j < n; ++j)
            id = (id ^ b[j]) * 1099511628211ull;
    };
    for (size_t i = 0; i < scene.hierarchy.size(); ++i) {
        const auto parent = scene.hierarchy[i].parent;
        mix(&parent, sizeof(parent));
        mix(&scene.localTransform[i], sizeof(glm::mat4));
        const auto name = tour::getNodeName(scene, int(i));
        mix(name.c_str(), name.size() + 1);
    }
    for (const auto& mesh : scene.tables.meshes) {
        mix(&mesh.node, sizeof(mesh.node));
        mix(&mesh.mesh, sizeof(mesh.mesh));
    }
    return id;
}

fs::path FrameFile(const fs::path& dir, uint64_t serial) {
    return dir / (std::to_string(serial) + ".pose");
}
} // namespace

bool EditorApp::StartSessionFeed() {
    auto& s = m_sessionFeed;
    if (s.folder.empty())
        return true;
    if (!m_world || m_world->m_hierarchy.hierarchy.empty())
        return false;
    s.scene = m_tcpScene;
    s.identity = PoseIdentity(m_world->m_hierarchy);
    std::error_code ec;
    if (s.receive) {
        m_discardOnExit = true;
        ImGui::GetIO().SetAppAcceptingEvents(false);
        if (!fs::is_directory(s.folder, ec) || ec)
            return false;
        if (!s.captures.empty() && !fs::create_directory(s.captures, ec))
            return false;
        return true;
    }
    // A publisher must own a new directory. Never reuse an earlier run.
    if (!fs::create_directory(s.folder, ec))
        return false;
    PublishPose(nullptr);
    return !s.failed;
}

void EditorApp::StopSessionFeed(const char* reason) {
    m_sessionFeed.failed = true;
    Log(std::string("Scene preview stopped. ") + reason, console::Level::Warning);
}

void EditorApp::PublishPose(const EditCmd* cmd) {
    auto& s = m_sessionFeed;
    if (s.folder.empty() || !s.scene || s.receive || s.failed || m_replayingTour)
        return;
    if (!m_world || s.scene != m_tcpScene)
        return StopSessionFeed("The author changed scenes.");
    const auto& scene = m_world->m_hierarchy;
    std::vector<Row> rows;
    auto add = [&](uint32_t node) {
        if (rows.size() >= MaxRoots || !tour::IsLiveSlot(scene, node))
            return false;
        Row row{node, {}};
        std::memcpy(row.matrix, &scene.localTransform[node], sizeof(row.matrix));
        if (!pose::Valid(row))
            return false;
        rows.push_back(row);
        return true;
    };
    if (cmd) {
        switch (cmd->verb) {
        case EditVerb::Translate:
        case EditVerb::Rotate:
        case EditVerb::Scale:
            if (!add(cmd->node))
                return StopSessionFeed("Invalid transform.");
            break;
        case EditVerb::TransformGesture:
            for (const auto& item : cmd->transforms)
                if (!add(item.node))
                    return StopSessionFeed("Invalid transform group.");
            break;
        default:
            return StopSessionFeed("Only local transforms can be shared in this session.");
        }
    }
    Header header{s.identity, s.next, Version, uint32_t(rows.size())};
    const auto target = FrameFile(s.folder, s.next);
    const auto pending = s.folder / "writing.tmp";
    std::ofstream out(pending, std::ios::binary);
    out.write(reinterpret_cast<const char*>(&header), sizeof(header));
    if (!rows.empty())
        out.write(reinterpret_cast<const char*>(rows.data()), rows.size() * sizeof(Row));
    out.close();
    std::error_code ec;
    if (out)
        fs::rename(pending, target, ec);
    if (!out || ec)
        return StopSessionFeed("Could not publish the gesture.");
    std::fprintf(
        stderr, "[Author] sequence=%llu roots=%u\n", (unsigned long long)s.next, header.count);
    ++s.next;
}

void EditorApp::PollSessionFeed() {
    auto& s = m_sessionFeed;
    if (!s.receive || s.failed || s.capture || !s.scene || (m_frameCounter & 3u))
        return;
    if (!m_world || s.scene != m_tcpScene)
        return StopSessionFeed("The spectator changed scenes.");
    std::error_code ec;
    const auto path = FrameFile(s.folder, s.next);
    if (!fs::exists(path, ec)) {
        if (ec)
            StopSessionFeed("Cannot access the session.");
        return;
    }
    if (!fs::is_regular_file(fs::symlink_status(path, ec)) || ec)
        return StopSessionFeed("Expected a regular pose file.");
    std::ifstream in(path, std::ios::binary);
    const auto& scene = m_world->m_hierarchy;
    std::vector<Row> rows;
    auto live = [&](uint32_t node) { return tour::IsLiveSlot(scene, node); };
    if (!pose::Read(in, s.identity, s.next, live, rows))
        return StopSessionFeed("Invalid gesture, sequence or source scene.");
    EditCmd edit;
    edit.verb = EditVerb::TransformGesture;
    edit.transforms.reserve(rows.size());
    for (const auto& row : rows) {
        glm::mat4 local;
        std::memcpy(&local, row.matrix, sizeof(row.matrix));
        edit.transforms.push_back({row.node, scene.localTransform[row.node], local});
    }
    // Commit once, after validating every member. Deliberately bypass the
    // author's history, autosave, scratch and publication machinery.
    if (!rows.empty()) {
        ExecCmd(edit, true);
        m_world->InvalidateMeshBounds();
    }
    std::fprintf(stderr,
                 "[Spectator] sequence=%llu roots=%u dirty=%d\n",
                 (unsigned long long)s.next,
                 unsigned(rows.size()),
                 int(TourDirty()));
    if (!s.captures.empty() && s.next < 64)
        s.capture = m_frameCounter + 12;
    ++s.next;
}
} // namespace editor
