// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_animation_cues.h"
#include "editor_app.h"
#include <algorithm>
#include <cmath>
#include <filesystem>

namespace editor {
void EditorApp::NotifyAssetChanged(const std::string& path,
                                   AssetUpdates::Kind kind,
                                   AssetUpdates::Source source,
                                   uint64_t version,
                                   uint64_t session) {
    std::string guid;
    if (!m_assetDb.IsOpen() || !m_assetDb.GuidForPath(path, guid))
        return;
    if (kind == AssetUpdates::Kind::Effect && source != AssetUpdates::Source::Editor &&
        !m_effect.path.empty()) {
        // The watcher coalesces rapid writes. The user can load B between
        // notifications for A -> B -> A. Reconcile this document separately
        // before deduplicating the event for other registry consumers.
        std::error_code ec;
        if (std::filesystem::equivalent(path, m_effect.path, ec)) {
            if (guid != m_effect.guid)
                m_effect.external = true;
            else if (version && version == AssetUpdates::revision(m_effect.source))
                m_effect.external = false;
            else if (m_effect.dirty || !m_effect.open(m_effect.path))
                m_effect.external = true;
            else if (m_workspace == Workspace::Particles)
                ++m_tcpScene;
        }
    }
    if (source == AssetUpdates::Source::Editor)
        session = m_tcpOwner;
    if (!m_assetChanges.publish(guid, kind, source, version, session))
        return;
    if (kind == AssetUpdates::Kind::Effect) {
        std::string error;
        if (!m_assetDb.AdoptFile(path, guid, "particle", error))
            Log("Registry refresh failed: " + error);
    }
    if (kind == AssetUpdates::Kind::Animation || kind == AssetUpdates::Kind::Graph) {
        std::string error;
        if (!m_assetDb.AdoptFile(
                path, guid, kind == AssetUpdates::Kind::Animation ? "anim" : "statemachine", error))
            Log("Registry refresh failed: " + error);
    }
    if (source == AssetUpdates::Source::Editor)
        return;
    // Keep an active draft and playback intact even during external re-export.
    // Inactive inspectors load the new bytes when opened again.
    std::string cached;
    if (!m_assetGenericPath.empty() && m_assetDb.GuidForPath(m_assetGenericPath, cached) &&
        cached == guid) {
        if (m_assetGenericPath != m_assetsSel)
            m_assetGenericPath.clear();
        else if (kind == AssetUpdates::Kind::Animation)
            m_animationSourceChanged =
                !version || version != AssetUpdates::revision(m_animationSourceText);
    }
    m_assetUpdateGuid = guid;
    if (ImGui::GetCurrentContext())
        m_assetNoticeUntil = ImGui::GetTime() + 8;
}

const char* EditorApp::ResolveProjectClip(const tcp::Action& a, std::string& path) {
    using tcp::CueEdit;
    using tcp::Verb;
    namespace fs = std::filesystem;
    if (a.project != m_projectGeneration || a.scene != a.project)
        return "stale_project";
    if (a.mode != tcp::WorkMode::Background || a.verb != Verb::AnimationAsset)
        return "background_only";
    const bool write = a.edit != CueEdit::Inspect && a.edit != CueEdit::Read;
    if (write && !m_tcpConfig.projectWrites)
        return "project_read_only";
    std::string guid;
    if (!m_assetDb.IsOpen() || !m_assetDb.PathForGuid(a.motionGuid.data(), path) || path.empty() ||
        !m_assetDb.GuidForPath(path, guid) || guid != a.motionGuid.data())
        return "asset_not_found";
    std::error_code ec;
    auto rel = fs::relative(path, m_projectRoot, ec);
    if (ec || rel.empty() || !rel.is_relative() || *rel.begin() == ".." ||
        !fs::is_regular_file(path, ec) || fs::is_symlink(path, ec) || ec ||
        ClassifyBrowserInspector(path) != BrowserInspectorKind::AnimationClip)
        return "invalid_asset";
    if (write) {
        const auto owns = [&](const std::string& other) {
            return !other.empty() && fs::equivalent(path, other, ec);
        };
        auto* player = m_stateGraph.Player();
        const auto* playing = player ? player->CurrentMotion() : nullptr;
        if (CueEditsPending(path) || owns(m_assetsSel) || owns(m_prefabAnimationSource) ||
            (playing && playing->guid == guid) || m_cookRunning || TaskWindowBlocking())
            return "asset_busy";
    }
    return nullptr;
}

struct EditorApp::ClipWork {
    tcp::Action request;
    std::string path;
    std::string source;
    StagedClipCues staged;
    tcp::Result result;
    bool changed = false;

    tcp::Result prepare() {
        using tcp::CueEdit;
        constexpr size_t limit = 16u * 1024u * 1024u;
        const auto& a = request;
        const bool write = a.edit != CueEdit::Inspect && a.edit != CueEdit::Read;
        std::error_code ec;
        tcp::Result reply;
        reply.scene = a.scene;
        std::string error;
        if (std::filesystem::file_size(path, ec) > limit || ec)
            return {"asset_too_large"};
        if (!ReadCueSource(path, source, limit))
            return {"read_failed"};
        auto version = AssetUpdates::revision(source);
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
            auto& data = reply.data.emplace<tcp::CueInfo>();
            data.sound = cue.kind == tour::CueKind::Sound;
            data.time = cue.time;
            data.truncated = cue.tag.size() >= data.tag.size();
            std::copy_n(
                cue.tag.data(), std::min(data.tag.size() - 1, cue.tag.size()), data.tag.begin());
            return reply;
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
            auto saved = ReplaceClipCues(source, a.take, cues);
            if (saved.size() > limit)
                return {"asset_too_large"};
            changed = saved != source;
            if (changed) {
                if (!staged.stage(path, saved).empty())
                    return {"save_failed"};
                version = AssetUpdates::revision(saved);
            }
        }
        reply.data = tcp::AnimationAssetInfo{
            version, 0, cues.size(), doc.clips.size(), clip.duration, clip.fps};
        return reply;
    }
};

tcp::Result EditorApp::TcpProject(const tcp::Action& a) {
    using tcp::Verb;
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
    auto job = std::make_shared<ClipWork>();
    job->request = a;
    if (const char* error = ResolveProjectClip(a, job->path))
        return {error};
    // One bounded clip request at a time. Never access a live editor object
    // or mutate a source from the worker.
    m_tcpClip = std::async(std::launch::async, [job] {
        job->result = job->prepare();
        return job;
    });
    return result;
}

tcp::Result EditorApp::FinishProjectClip() {
    auto job = m_tcpClip.get();
    if (!m_tcp.clipCurrent())
        return {"cancelled"};
    std::string path;
    if (const char* error = ResolveProjectClip(job->request, path))
        return {error};
    if (path != job->path)
        return {"stale_asset"};
    auto& result = job->result;
    if (auto* info = std::get_if<tcp::AnimationAssetInfo>(&result.data)) {
        if (job->changed) {
            if (!job->staged.commit(path, job->source).empty())
                return {"save_failed"};
            NotifyAssetChanged(path,
                               AssetUpdates::Kind::Animation,
                               AssetUpdates::Source::Background,
                               info->version,
                               job->request.session);
        }
        info->cursor = m_assetChanges.cursor();
    }
    return result;
}
} // namespace editor
