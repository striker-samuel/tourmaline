// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_animation_cues.h"
#include "editor_app.h"
#include <algorithm>
#include <cmath>
#include <filesystem>

namespace editor {
namespace {
uint64_t SourceVersion(std::string_view source) {
    // Revision of the exact source including comments, independent of file timestamps.
    uint64_t version = 14695981039346656037ull;
    for (unsigned char c : source)
        version = (version ^ c) * 1099511628211ull;
    return version;
}
} // namespace

void EditorApp::NotifyAssetChanged(const std::string& path,
                                   AssetUpdates::Kind kind,
                                   bool background) {
    std::string guid;
    if (!m_assetDb.IsOpen() || !m_assetDb.GuidForPath(path, guid))
        return;
    if (kind == AssetUpdates::Kind::Animation) {
        std::string error;
        if (!m_assetDb.AdoptFile(path, guid, "anim", error))
            Log("Animation saved but registry refresh failed: " + error);
    }
    m_assetChanges.publish(guid, kind, background);
    if (!background)
        return;
    // Invalidate only the matching preview. Do not select, reopen, or switch workspaces.
    std::string cached;
    if (!m_assetGenericPath.empty() && m_assetDb.GuidForPath(m_assetGenericPath, cached) &&
        cached == guid)
        m_assetGenericPath.clear();
    m_assetUpdateNotice = std::filesystem::path(path).filename().string();
    if (ImGui::GetCurrentContext())
        m_assetNoticeUntil = ImGui::GetTime() + 5;
}

tcp::Result EditorApp::TcpProject(const tcp::Action& a) {
    using tcp::CueEdit;
    using tcp::Verb;
    namespace fs = std::filesystem;
    tcp::Result result;
    result.scene = a.scene;
    if (a.verb == Verb::Changes) {
        result.data = m_assetChanges.after(a.version);
        return result;
    }
    if (a.verb == Verb::Asset || a.verb == Verb::AssetId) {
        result = TcpInspect(a);
        result.scene = a.scene;
        return result;
    }
    if (a.mode != tcp::WorkMode::Background || a.verb != Verb::AnimationAsset)
        return {"background_only"};
    const bool write = a.edit != CueEdit::Inspect && a.edit != CueEdit::Read;
    if (write && !m_tcpConfig.projectWrites)
        return {"project_read_only"};
    std::string path, guid;
    if (!m_assetDb.IsOpen() || !m_assetDb.PathForGuid(a.motionGuid.data(), path) || path.empty() ||
        !m_assetDb.GuidForPath(path, guid) || guid != a.motionGuid.data())
        return {"asset_not_found"};
    std::error_code ec;
    auto rel = fs::relative(path, m_projectRoot, ec);
    if (ec || rel.empty() || !rel.is_relative() || *rel.begin() == ".." ||
        !fs::is_regular_file(path, ec) || fs::is_symlink(path, ec) || ec ||
        ClassifyBrowserInspector(path) != BrowserInspectorKind::AnimationClip)
        return {"invalid_asset"};
    if (write) {
        const auto owns = [&](const std::string& other) {
            return !other.empty() && fs::equivalent(path, other, ec);
        };
        auto* player = m_stateGraph.Player();
        const auto* playing = player ? player->CurrentMotion() : nullptr;
        if (owns(m_assetsSel) || owns(m_prefabAnimationSource) ||
            (playing && playing->guid == guid) || m_cookRunning || TaskWindowBlocking())
            return {"asset_busy"};
    }
    std::string source, error;
    // Bound a single editor-thread operation, including the parse and temporary copy.
    if (fs::file_size(path, ec) > 16u * 1024u * 1024u || ec)
        return {"asset_too_large"};
    if (!ReadCueSource(path, source))
        return {"read_failed"};
    auto version = SourceVersion(source);
    if (write && version != a.version)
        return {"stale_asset"};
    tour::AnimDoc doc;
    std::vector<std::string> warnings;
    if (!tour::LoadTourAnimText(source, doc, error, &warnings) || !warnings.empty())
        return {"invalid_animation"};
    if (a.take >= doc.clips.size())
        return {"invalid_take"};
    auto& clip = doc.clips[a.take];
    if (!std::isfinite(clip.duration) || !std::isfinite(clip.fps))
        return {"invalid_animation"};
    auto& cues = clip.cues;
    if (a.edit != CueEdit::Inspect && a.edit != CueEdit::Add && size_t(a.cursor) >= cues.size())
        return {"invalid_cue"};
    if (a.edit == CueEdit::Read) {
        const auto& cue = cues[size_t(a.cursor)];
        auto& data = result.data.emplace<tcp::CueInfo>();
        data.sound = cue.kind == tour::CueKind::Sound;
        data.time = cue.time;
        data.truncated = cue.tag.size() >= data.tag.size();
        std::copy_n(
            cue.tag.data(), std::min(data.tag.size() - 1, cue.tag.size()), data.tag.begin());
        return result;
    }
    if (write) {
        if (a.edit == CueEdit::Remove)
            cues.erase(cues.begin() + a.cursor);
        else {
            tour::AnimationCue cue{a.animationValue,
                                   a.sound ? tour::CueKind::Sound : tour::CueKind::Effect,
                                   a.tag.data()};
            if (!cue.Valid(clip.duration))
                return {"invalid_cue"};
            if (a.edit == CueEdit::Add)
                cues.push_back(cue);
            else
                cues[size_t(a.cursor)] = cue;
            std::stable_sort(
                cues.begin(), cues.end(), [](auto& x, auto& y) { return x.time < y.time; });
        }
        std::string saved;
        if (!SaveClipCues(path, source, a.take, cues, &saved).empty())
            return {"save_failed"};
        version = SourceVersion(saved);
        if (saved != source)
            NotifyAssetChanged(path, AssetUpdates::Kind::Animation, true);
    }
    result.data = tcp::AnimationAssetInfo{
        version, m_assetChanges.cursor(), cues.size(), doc.clips.size(), clip.duration, clip.fps};
    return result;
}
} // namespace editor
