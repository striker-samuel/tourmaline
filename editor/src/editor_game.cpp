// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"
#include <Engine/App/world.h>
#include <Engine/Scene/scene.h>
#include <imgui.h>

#include <chrono>
#include <cstdio>
#include <utility>

namespace editor {
namespace {
// Read authored values directly. An edit that has not reached the next
// transform flush yet takes precedence over its retained double shadow.
glm::dmat4 Local(const tour::TransformHierarchy& scene, uint32_t node) {
    if (node < scene.localTransformDouble.size() && node < scene.localTransformFloatShadow.size() &&
        scene.localTransform[node] == scene.localTransformFloatShadow[node])
        return scene.localTransformDouble[node];
    return glm::dmat4(scene.localTransform[node]);
}

struct EntryIndex {
    struct Row {
        uint32_t node;
        uint32_t parent;
    };
    std::vector<Row> order;
    glm::dmat4 placement{1.0};

    // Build just a parent-first index. No copy of transforms, components,
    // undo data or render resources. A reference walks only its own children.
    bool Build(const tour::TransformHierarchy& scene,
               const std::unordered_set<uint32_t>& deleted,
               uint32_t anchor) {
        const auto& links = scene.hierarchy;
        const size_t count = links.size();
        if (count != scene.localTransform.size() || count >= UINT32_MAX)
            return false;
        if (anchor == UINT32_MAX) {
            order.reserve(count);
            for (uint32_t n = 0; n < count; ++n)
                if (links[n].parent < 0 && !deleted.contains(n))
                    order.push_back({n, 0});
        } else {
            if (anchor >= count)
                return false;
            order.push_back({anchor, 0});
            size_t depth = 0;
            for (int n = int(anchor); n >= 0; n = links[n].parent) {
                if (size_t(n) >= count || ++depth > count || deleted.contains(uint32_t(n)))
                    return false;
                placement = Local(scene, uint32_t(n)) * placement;
            }
        }
        size_t edges = 0;
        for (size_t i = 0; i < order.size(); ++i) {
            const uint32_t parent = order[i].node;
            for (int n = links[parent].firstChild; n >= 0; n = links[n].nextSibling) {
                if (size_t(n) >= count || ++edges > count || links[n].parent != int(parent))
                    return false;
                if (!deleted.contains(uint32_t(n)))
                    order.push_back({uint32_t(n), uint32_t(i + 1)});
            }
        }
        return true;
    }

    PlayView View(const tour::TransformHierarchy& scene, uint32_t anchor) const {
        return {order.size(),
                [this, &scene, anchor](uint64_t i, tour_node_v1& out) {
                    const auto [node, parent] = order[size_t(i)];
                    out.id = i + 1;
                    out.parent_id = parent;
                    const auto transform = node == anchor ? placement : Local(scene, node);
                    for (int col = 0; col < 4; ++col)
                        for (int row = 0; row < 4; ++row)
                            out.local[col * 4 + row] = transform[col][row];
                    return true;
                },
                [this, &scene, anchor](uint64_t i, uint64_t ordinal, uint64_t& id) -> int32_t {
                    const auto node = order[size_t(i)].node;
                    // Audio slots can carry a resolved catalog ID. A local
                    // mesh/material index or source GUID is never such an ID.
                    if (const auto* row = FindAudioSource(scene, node)) {
                        const auto& sounds = row->source.sounds;
                        if (ordinal < sounds.size()) {
                            id = sounds[size_t(ordinal)].soundId;
                            return id ? TOUR_OK : TOUR_UNSUPPORTED;
                        }
                        ordinal -= sounds.size();
                    }
                    const unsigned loose = unsigned(node == anchor) +
                                           unsigned(FindMesh(scene, node) != nullptr) +
                                           unsigned(FindMaterial(scene, node) != nullptr);
                    return ordinal < loose ? TOUR_UNSUPPORTED : TOUR_FINISHED;
                }};
    }
};
} // namespace

PlayTarget EditorApp::GameTarget(uint64_t instance) const {
    if (!m_world || !instance)
        return {};
    if (instance == 1)
        return {m_playDocument, 1};
    const auto index = size_t(instance - 2);
    if (!m_playEntry || index >= m_references.size() || m_referenceLayout.unloaded.contains(index))
        return {};
    const uint32_t anchor = RefPlaceholderNode(index);
    if (anchor >= m_world->m_hierarchy.hierarchy.size() || m_deletedNodes.contains(anchor))
        return {};
    return {m_playDocument, instance, anchor};
}

void EditorApp::ReportPlay(std::string text) {
    m_playMessage = std::move(text);
    Log("Game: " + m_playMessage);
}

bool EditorApp::QueueGamePlay(uint64_t instance,
                              bool restart,
                              const std::filesystem::path* recording,
                              std::span<const uint8_t> bytes) {
    const auto target = GameTarget(instance);
    if ((!m_playEntry && !m_cppEntry) || !target.document || m_playBridge.Disabled()) {
        ReportPlay("Select a loaded scene and a linked game");
        return false;
    }
    std::string error;
    if (recording) {
        if (!m_playEntry || restart ||
            !m_playQueue.Replay(target, *recording, m_gameSession, error)) {
            ReportPlay(error.empty() ? "Replay is unavailable for this entry" : error);
            return false;
        }
    } else if (!bytes.empty()) {
        if (!m_playEntry || restart || bytes.size() > PlayQueue::maxBytes ||
            !m_playQueue.Start({target, TOUR_REPLAY, {bytes.begin(), bytes.end()}},
                               m_gameSession)) {
            ReportPlay("Replay is unavailable for this entry");
            return false;
        }
    } else if (!m_playQueue.Start({target}, m_gameSession, restart)) {
        ReportPlay("Another game action is pending or active");
        return false;
    }
    if (!m_gameSession.Active())
        m_playBridge.metrics = {};
    m_playChoice = instance;
    m_playMessage = recording || !bytes.empty() ? "Replay queued"
                    : restart                   ? "Restart queued"
                                                : "Play queued";
    return true;
}

void EditorApp::ApplyGamePlayRequest() {
    if (!m_playQueue.pending && !m_playQueue.stop)
        return;
    try {
        std::string error;
        const bool stopping = m_playQueue.stop;
        auto request = m_playQueue.Take(m_gameSession, m_playDocument, error);
        if (stopping)
            m_playActive = {};
        if (!request) {
            ReportPlay(!error.empty()            ? error
                       : m_playBridge.Disabled() ? m_playBridge.status
                                                 : "Stopped");
            return;
        }
        const auto target = request->target;
        if (m_playBridge.Disabled() || target != GameTarget(target.instance)) {
            ReportPlay("Play canceled because the selected instance is no longer available");
            return;
        }
        if (m_cppEntry) {
            const GameEntryContext ctx{*m_world, *this, m_projectRoot};
            if (m_gameSession.StartWith(
                    [&]() { return std::optional<GameSession>(m_cppEntry(ctx)); })) {
                m_playActive = target;
                ReportPlay("Playing the authored document");
            }
            return;
        }
        if (!m_playEntry)
            return;
        const auto start = std::chrono::steady_clock::now();
        m_playBridge.logger = [this](std::string_view message) { Log(std::string(message)); };
        EntryIndex index;
        const auto& scene = m_world->m_hierarchy;
        if (!index.Build(scene, m_deletedNodes, target.anchor)) {
            ReportPlay("The selected hierarchy is unavailable or invalid");
            return;
        }
        const auto view = index.View(scene, target.anchor);
        auto& m = m_playBridge.metrics;
        m.indexBytes = index.order.capacity() * sizeof(EntryIndex::Row);
        m.prepareMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                .count();
        const auto revision =
            m_sceneChangeRevision + m_lightRevision + scene.globalTransformRevision;
        if (m_playBridge.Start(m_playEntry, *request, revision, view, m_gameSession))
            m_playActive = target;
        std::string message = m_playBridge.status;
        if (m_gameSession.Active()) {
            message += "  ";
            message += target.instance == 1 ? "Whole document"
                                            : m_references[size_t(target.instance - 2)].name;
        }
        ReportPlay(std::move(message));
        char details[320];
        std::snprintf(details,
                      sizeof(details),
                      "Play instance %llu, %llu nodes, %llu index bytes, %llu recording bytes, "
                      "prepare %.3f ms, entry %.3f ms",
                      (unsigned long long)target.instance,
                      (unsigned long long)m.nodes,
                      (unsigned long long)m.indexBytes,
                      (unsigned long long)m.recordingBytes,
                      m.prepareMs,
                      m.entryMs);
        Log(details);
    } catch (const std::exception& e) {
        ReportPlay(std::string("Game entry failed: ") + e.what());
    } catch (...) {
        ReportPlay("Game entry failed");
    }
}

void EditorApp::TickGamePlay(float dt) {
    if (!m_gameSession.Active())
        return;
    try {
        const bool first = m_playEntry && !m_playBridge.metrics.ticked;
        m_gameSession.Tick(dt);
        if (first && m_playBridge.metrics.ticked)
            Log("Game first tick " + std::to_string(m_playBridge.metrics.firstTickMs) + " ms");
        if (!m_gameSession.Active()) {
            m_playActive = {};
            ReportPlay(m_playEntry ? m_playBridge.status : "Stopped");
        }
    } catch (...) {
        m_playActive = {};
        ReportPlay("Game tick failed");
    }
}

void EditorApp::StopGamePlay() {
    // All document and project teardown paths pass through here.
    ++m_playDocument;
    m_playActive = {};
    m_playChoice = 1;
    const bool canceled = m_playQueue.pending.has_value();
    m_playQueue = {};
    m_playBridge.metrics = {};
    if (!m_gameSession.Active()) {
        if (!m_playBridge.Disabled())
            m_playMessage.clear();
        if (canceled)
            ReportPlay("Play canceled because the document changed");
        return;
    }
    try {
        m_gameSession.Stop();
        ReportPlay(m_playBridge.Disabled() ? m_playBridge.status : "Stopped");
    } catch (...) {
        ReportPlay("Game shutdown failed");
    }
}

void EditorApp::DrawPlayMenu() {
    if (!m_playEntry && !m_cppEntry) {
        ImGui::TextDisabled("No linked game");
        return;
    }
    const bool active = m_gameSession.Active();
    const bool pending = m_playQueue.pending.has_value() || m_playQueue.stop;
    if (m_playEntry && ImGui::BeginMenu("Play scene", m_world && !active && !pending)) {
        if (ImGui::MenuItem("1  Whole document", nullptr, m_playChoice == 1))
            m_playChoice = 1;
        ImGui::Separator();
        for (size_t i = 0; i < m_references.size(); ++i) {
            const auto& ref = m_references[i];
            if (ref.root)
                continue;
            const auto id = i + 2;
            const auto target = GameTarget(id);
            ImGui::PushID(int(i));
            const std::string label =
                std::to_string(id) + "  " + (ref.name.empty() ? ref.source : ref.name);
            if (ImGui::MenuItem(label.c_str(), nullptr, m_playChoice == id, target.document != 0))
                m_playChoice = id;
            if (!target.document && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip("Load this reference before starting Play.");
            ImGui::PopID();
        }
        ImGui::EndMenu();
    }
    const bool start =
        !active && !pending && !m_playBridge.Disabled() && GameTarget(m_playChoice).document;
    if (ImGui::MenuItem("Play", nullptr, false, start))
        QueueGamePlay(m_playChoice);
    if (m_playEntry && ImGui::MenuItem("Replay recording...", nullptr, false, start)) {
        std::string file;
        if (NativeOpenFile(file, false, true)) {
            const auto path = std::filesystem::u8path(file);
            QueueGamePlay(m_playChoice, false, &path);
        }
    }
    if (ImGui::MenuItem("Restart", nullptr, false, active && !pending))
        QueueGamePlay(m_playActive.instance, true);
    if (ImGui::MenuItem("Stop", nullptr, false, active || pending))
        m_playQueue.Stop();
    if (!m_playMessage.empty())
        ImGui::TextDisabled("%s", m_playMessage.c_str());
}
} // namespace editor
