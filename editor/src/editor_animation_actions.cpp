// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_animation_cues.h"
#include "editor_app.h"

namespace editor {
bool EditorApp::CueEditsPending(const std::string& path) const {
    if (m_cueEdits.contains(path))
        return true;
    for (const auto& [pending, _] : m_cueEdits) {
        std::error_code ec;
        if (std::filesystem::equivalent(path, pending, ec))
            return true;
    }
    return false;
}

bool EditorApp::ValidCueSource() const {
    return std::none_of(
        m_animationInspectWarnings.begin(), m_animationInspectWarnings.end(), [](const auto& w) {
            return w.starts_with("invalid cue") || w.find(": cue outside") != std::string::npos;
        });
}

const char* EditorApp::EditClipTag(tcp::CueEdit action,
                                   int index,
                                   tour::CueKind kind,
                                   std::string_view name) {
    using tcp::CueEdit;
    if (!m_animationInspectDoc || m_assetGenericPath != m_assetsSel ||
        size_t(m_animationInspectClip) >= m_animationInspectDoc->clips.size())
        return "not_ready";
    if (!ValidCueSource())
        return "invalid_source";
    auto& clip = m_animationInspectDoc->clips[size_t(m_animationInspectClip)];
    const bool add = action == CueEdit::Add;
    const bool erase = action == CueEdit::Remove;
    if (!add && size_t(index) >= clip.cues.size())
        return "invalid_cue";
    tour::AnimationCue cue{m_cueDraft.time, kind, CueTag(kind, name)};
    if (!erase && (!cue.Valid(clip.duration) || cue.tag.size() >= sizeof(m_cueDraft.tag)))
        return "invalid_tag";
    auto next = clip.cues;
    if (erase)
        next.erase(next.begin() + index);
    else if (add)
        next.push_back(cue);
    else
        next[size_t(index)] = cue;
    std::stable_sort(
        next.begin(), next.end(), [](const auto& a, const auto& b) { return a.time < b.time; });
    if (std::equal(next.begin(), next.end(), clip.cues.begin(), clip.cues.end(), SameCue))
        return nullptr;
    auto [asset, first] = m_cueEdits.try_emplace(m_assetsSel);
    if (first)
        asset->second.original = m_animationSourceText;
    asset->second.update(size_t(m_animationInspectClip), clip.cues, next);
    if (asset->second.takes.empty())
        m_cueEdits.erase(asset);
    clip.cues = std::move(next);
    if (PrefabPlayingClip())
        m_prefabAnimationClip.cues = clip.cues;
    m_cueDraft.error.clear();
    m_cueDraft.selected = -1;
    m_cueDraft.tag[0] = 0;
    ++m_tcpScene;
    return nullptr;
}

bool EditorApp::SaveCueChanges(const std::string& path) {
    auto item = m_cueEdits.find(path);
    if (item == m_cueEdits.end())
        return true;
    auto& changes = item->second;
    std::string saved = changes.original;
    for (const auto& [index, take] : changes.takes)
        saved = ReplaceClipCues(saved, index, take.after);
    StagedClipCues staged;
    auto error = staged.stage(path, saved);
    if (error.empty())
        error = staged.commit(path, changes.original);
    if (!error.empty()) {
        if (m_assetGenericPath == path) {
            m_cueDraft.error = error;
            m_animationSourceChanged |= error.starts_with("Animation changed on disk");
        }
        Log(path + " " + error, console::Level::Error);
        return false;
    }
    if (m_assetGenericPath == path) {
        m_animationSourceText = saved;
        m_animationSourceChanged = false;
        m_assetGenericPreview = ReadBrowserFilePreview(path);
        m_cueDraft.error.clear();
    }
    NotifyAssetChanged(path,
                       AssetUpdates::Kind::Animation,
                       AssetUpdates::Source::Editor,
                       AssetUpdates::revision(saved));
    m_cueEdits.erase(item);
    ++m_tcpScene;
    return true;
}

bool EditorApp::SaveAllCueChanges() {
    while (!m_cueEdits.empty()) {
        const auto path = m_cueEdits.begin()->first;
        if (!SaveCueChanges(path))
            return false;
    }
    return true;
}

bool EditorApp::LoadInspectedAnimation(bool discard) {
    const bool replacing = m_animationInspectDoc.has_value();
    const bool attached = PrefabPlayingClip();
    const bool sameSource =
        m_prefabAnimationPreview && !m_graphPose && m_prefabAnimationSource == m_assetsSel;
    const bool retry = !m_animationInspectError.empty();
    if (replacing || retry)
        m_assetGenericPreview = ReadBrowserFilePreview(m_assetsSel);
    m_animationInspectWarnings.clear();
    m_animationInspectError.clear();
    std::string source;
    tour::AnimDoc next;
    const bool loaded = ReadCueSource(m_assetsSel, source);
    const auto pending = m_cueEdits.find(m_assetsSel);
    const bool restore = pending != m_cueEdits.end() && !discard;
    const bool conflict = restore && (!loaded || source != pending->second.original);
    if (restore)
        source = pending->second.original;
    if (!loaded && !restore)
        m_animationInspectError = "Cannot read animation";
    else if (!tour::LoadTourAnimText(
                 source, next, m_animationInspectError, &m_animationInspectWarnings) &&
             m_animationInspectError.empty())
        m_animationInspectError = "Invalid animation";
    if (discard && !m_animationInspectError.empty() && replacing) {
        m_cueDraft.error = m_animationInspectError;
        m_animationInspectError.clear();
        return false;
    }
    if (restore) {
        for (const auto& [index, take] : pending->second.takes)
            if (index < next.clips.size())
                next.clips[index].cues = take.after;
    } else if (discard && m_animationInspectError.empty() && pending != m_cueEdits.end()) {
        m_cueEdits.erase(pending);
        ++m_tcpScene;
    }
    if (!m_animationInspectError.empty()) {
        if (sameSource)
            StopPrefabAnimation();
        m_animationInspectDoc.reset();
        m_animationSourceText.clear();
        m_animationInspectClip = 0;
        m_cueDraft = {};
        return false;
    }

    int index = m_animationInspectClip;
    const bool changed = replacing && source != m_animationSourceText;
    if (changed) {
        index = MatchPreviewTake(*m_animationInspectDoc, index, next);
        if (index < 0)
            m_animationInspectWarnings.push_back(
                "The previous take is missing or ambiguous. Select the intended take.");
    }
    if (retry || changed)
        ++m_tcpScene; // old cue and take ordinals may no longer be valid
    const bool matched = size_t(index) < next.clips.size();
    if (replacing || !matched) {
        const ClipTimeline clock =
            attached ? m_prefabTimeline : static_cast<ClipTimeline>(m_cueDraft);
        m_cueDraft = {};
        if (matched) {
            static_cast<ClipTimeline&>(m_cueDraft) = clock;
            m_cueDraft.track = 0;
            m_cueDraft.fit();
            m_cueDraft.seek(next.clips[size_t(index)], clock.time);
        }
    }
    m_animationInspectClip = matched ? index : 0;
    m_animationSourceChanged = conflict;
    m_animationSourceText = std::move(source);
    m_animationInspectDoc = std::move(next);
    if (sameSource) {
        if (!attached || !matched) {
            StopPrefabAnimation();
        } else {
            const auto& clip = m_animationInspectDoc->clips[size_t(index)];
            if (clip.duration > 0 && std::isfinite(clip.duration)) {
                m_prefabAnimationClip = clip;
                m_previewClipIndex = index;
                m_prefabTimeline = m_cueDraft;
            } else {
                StopPrefabAnimation();
            }
        }
    }
    return true;
}

void EditorApp::InspectClip(int index) {
    const bool attached = PrefabPlayingClip();
    if (attached && index == m_animationInspectClip)
        return;
    m_animationInspectClip = index;
    m_cueDraft = {};
    if (attached && m_animationInspectDoc && size_t(index) < m_animationInspectDoc->clips.size()) {
        // Keep the preview attached when switching takes in this file.
        // Preserve the transport controls and start the next take at zero.
        const auto& clip = m_animationInspectDoc->clips[size_t(index)];
        if (!(clip.duration > 0) || !std::isfinite(clip.duration)) {
            StopPrefabAnimation();
            return;
        }
        m_prefabAnimationClip = clip;
        m_previewClipIndex = index;
        m_prefabTimeline.time = 0;
        m_prefabTimeline.track = 0;
        m_prefabTimeline.fit();
        static_cast<ClipTimeline&>(m_cueDraft) = m_prefabTimeline;
    }
}

void EditorApp::InspectCue(const tour::Clip& clip, int index) {
    const auto& cue = clip.cues[size_t(index)];
    m_cueDraft.selected = index;
    m_cueDraft.seek(clip, cue.time);
    m_cueDraft.kind = cue.kind == tour::CueKind::Sound ? 0 : 1;
    std::snprintf(
        m_cueDraft.tag, sizeof(m_cueDraft.tag), "%s", std::string(CueLabel(cue.tag)).c_str());
    m_cueDraft.error.clear();
}

bool EditorApp::PrefabPlayingClip() const {
    return m_prefabAnimationPreview && !m_graphPose && m_prefabAnimationSource == m_assetsSel &&
           m_previewClipIndex == m_animationInspectClip;
}

void EditorApp::SyncClipTransport() {
    if (!PrefabPlayingClip())
        return;
    m_prefabTimeline = m_cueDraft;
}

tcp::Result EditorApp::TcpAnimation(const tcp::Action& a) {
    using Op = tcp::AnimationOp;
    auto& graph = m_stateGraph;
    tcp::Result result;
    result.scene = m_tcpScene;
    auto& info = result.data.emplace<tcp::AnimationInfo>();
    if (a.verb == tcp::Verb::Machine) {
        if (m_workspace != Workspace::Graph || !graph.HasDocument())
            return {"not_ready"};
        switch (a.animation) {
        case Op::Reset:
        case Op::Tick:
            if (!graph.Preview(m_assetDb, a.animation == Op::Reset, a.animation == Op::Tick))
                return {"preview_failed"};
            break;
        case Op::Stop:
            graph.StopPreview();
            break;
        case Op::Set:
            if (!graph.SetInput(a.term.data(), a.animationValue))
                return {"invalid_input"};
            break;
        case Op::Transition:
        case Op::Priority: {
            const bool move = a.animation == Op::Priority;
            const size_t index = size_t(a.cursor);
            if (!(move ? graph.SetPriority(index, a.priority) : graph.SelectTransition(index)))
                return {"invalid_transition"};
            auto& data = result.data.emplace<tcp::TransitionInfo>();
            data.index = move ? a.priority : index;
            const auto label = graph.TransitionLabel(data.index);
            data.truncated = label.size() >= data.label.size();
            std::copy_n(
                label.data(), std::min(label.size(), data.label.size() - 1), data.label.begin());
            return result;
        }
        case Op::RefreshTakes:
            if (!graph.RefreshTakes(m_assetDb))
                return {"refresh_failed"};
            break;
        case Op::Take: {
            std::vector<StateMachineGraphEditor::Take> takes;
            std::string error;
            if (!graph.ReadTakes(m_assetDb, a.motionGuid.data(), takes, error))
                return {"invalid_binding"};
            if (size_t(a.cursor) >= takes.size())
                return {"invalid_clip"};
            const auto& take = takes[size_t(a.cursor)];
            auto& data = result.data.emplace<tcp::TakeInfo>();
            data.index = size_t(a.cursor);
            data.count = takes.size();
            data.duration = std::isfinite(take.duration) ? take.duration : 0.;
            data.fps = take.fps;
            data.tracks = take.tracks;
            data.cues = take.cues;
            data.playable = take.playable();
            data.truncated = take.name.size() >= data.name.size();
            std::copy_n(take.name.data(),
                        std::min(data.name.size() - 1, take.name.size()),
                        data.name.begin());
            return result;
        }
        case Op::Bind:
        case Op::Unbind: {
            tour::StateMotion binding{
                a.motionGuid.data(), uint32_t(a.cursor), a.loop, a.animationValue};
            if (!graph.BindMotion(
                    m_assetDb, a.term.data(), a.animation == Op::Bind ? &binding : nullptr))
                return {"invalid_binding"};
            break;
        }
        case Op::AddState:
            if (!graph.AddState(a.term.data()))
                return {"invalid_state"};
            break;
        case Op::AddParam:
            if (!graph.AddParameter(a.term.data(), a.parameter.data()))
                return {"invalid_parameter"};
            break;
        case Op::Connect:
            if (!graph.Connect(a.term.data(),
                               a.destination.data(),
                               a.parameter.data(),
                               a.comparison.data(),
                               a.animationValue))
                return {"invalid_transition"};
            break;
        case Op::MoveState:
            if (!graph.Move(a.term.data(), {a.points[0], a.points[1]}))
                return {"invalid_state"};
            break;
        case Op::Undo:
            graph.Undo();
            break;
        case Op::Redo:
            graph.Redo();
            break;
        case Op::Inspect:
            break;
        default:
            return {"bad_request"};
        }
        info.dirty = graph.Dirty();
        info.states = graph.Document().states.size();
        info.parameters = graph.Document().parameters.size();
        info.transitions = graph.Document().transitions.size();
        const auto* player = graph.Player();
        const std::string_view name = player ? player->CurrentName() : std::string_view("-");
        if (name.size() >= info.state.size())
            return {"name_too_long"};
        std::copy(name.begin(), name.end(), info.state.begin());
        if (const auto* motion = player ? player->CurrentMotion() : nullptr) {
            std::copy(motion->guid.begin(), motion->guid.end(), info.guid.begin());
            info.clip = motion->clip;
        }
        return result;
    }
    const bool preview = m_workspace == Workspace::Graph;
    const tour::Clip* clip = nullptr;
    ClipTimeline& clock = preview ? graph.Timeline() : m_cueDraft;
    if (preview) {
        clip = graph.PreviewClip();
        if (!clip || a.animation == Op::Select || a.animation == Op::Reload ||
            a.animation == Op::SaveTags || a.animation == Op::DiscardTags ||
            a.animation == Op::EditTag)
            return {"not_ready"};
        info.clip = graph.Player()->CurrentMotion()->clip;
    } else {
        if (m_workspace != Workspace::Animation || m_assetGenericPath != m_assetsSel)
            return {"not_ready"};
        if (a.animation == Op::Reload && m_cueEdits.contains(m_assetsSel))
            return {"unsaved_changes"};
        if (a.animation == Op::Reload || a.animation == Op::DiscardTags) {
            if (ClassifyBrowserInspector(m_assetsSel) != BrowserInspectorKind::AnimationClip)
                return {"not_ready"};
            if (!LoadInspectedAnimation(a.animation == Op::DiscardTags))
                return {"reload_failed"};
            result.scene = m_tcpScene;
        }
        if (!m_animationInspectDoc)
            return {"not_ready"};
        if (a.animation == Op::SaveTags) {
            if (!m_tcpConfig.projectWrites)
                return {"project_read_only"};
            std::string guid;
            std::error_code ec;
            const auto rel = std::filesystem::relative(m_assetsSel, m_projectRoot, ec);
            if (ec || rel.empty() || !rel.is_relative() || *rel.begin() == ".." ||
                std::filesystem::is_symlink(m_assetsSel, ec) || ec || !m_assetDb.IsOpen() ||
                !m_assetDb.GuidForPath(m_assetsSel, guid))
                return {"invalid_asset"};
            if (!SaveCueChanges(m_assetsSel))
                return {"save_failed"};
            result.scene = m_tcpScene;
        }
        const auto& clips = m_animationInspectDoc->clips;
        if (a.animation == Op::Select) {
            if (size_t(a.cursor) >= clips.size())
                return {"invalid_clip"};
            InspectClip(int(a.cursor));
        }
        info.clip = uint32_t(m_animationInspectClip);
        if (info.clip >= clips.size())
            return {"invalid_clip"};
        clip = &clips[info.clip];
    }
    if (!std::isfinite(clip->duration) || clip->duration <= 0)
        return {"invalid_clip"};
    switch (a.animation) {
    case Op::EditTag:
        if (const char* err = EditClipTag(a.edit,
                                          int(a.cursor),
                                          a.sound ? tour::CueKind::Sound : tour::CueKind::Effect,
                                          a.tag.data()))
            return {err};
        result.scene = m_tcpScene;
        break;
    case Op::Joint: {
        if (!m_prefab.world || m_prefabAnimationClusterIndex >= m_prefab.world->pages.size())
            return {"no_skeleton"};
        const auto& page = *m_prefab.world->pages[m_prefabAnimationClusterIndex];
        if (!page.hasSkeleton || size_t(a.cursor) >= page.m_hierarchy.localTransform.size())
            return {"invalid_joint"};
        const auto& matrix = page.m_hierarchy.localTransform[size_t(a.cursor)];
        auto& transform = result.data.emplace<tcp::MatrixInfo>();
        transform.node = uint32_t(a.cursor);
        const auto column = [&](int i) {
            return tcp::Triple{matrix[i].x, matrix[i].y, matrix[i].z};
        };
        transform.x = column(0);
        transform.y = column(1);
        transform.z = column(2);
        transform.origin = column(3);
        return result;
    }
    case Op::Attach:
        if (!StartPrefabAnimation(*clip, preview))
            return {"no_skeleton"};
        if (!preview)
            clock.play(*clip);
        break;
    case Op::Follow:
        m_followPreviewMotion = a.cursor != 0;
        break;
    case Op::Detach:
        StopPrefabAnimation();
        break;
    case Op::Play:
        clock.play(*clip);
        break;
    case Op::Pause:
        clock.playing = false;
        break;
    case Op::Next:
    case Op::Previous:
        clock.step(*clip, a.animation == Op::Next);
        break;
    case Op::PreviousKey:
    case Op::NextKey:
        if (!clock.key(*clip, a.animation == Op::NextKey))
            return {"no_key"};
        break;
    case Op::Track:
        if (a.cursor >= clip->tracks.size() + clip->blendShapes.size())
            return {"invalid_track"};
        clock.track = int(a.cursor);
        break;
    case Op::Range:
        if (a.rangeEnd > clip->duration)
            return {"invalid_range"};
        clock.setWindow(*clip, a.animationValue, a.rangeEnd - a.animationValue);
        break;
    case Op::Fit:
        clock.fit();
        break;
    case Op::Seek:
        clock.seek(*clip, a.animationValue);
        break;
    case Op::Rate:
        clock.speed = a.animationValue;
        break;
    case Op::Loop:
        clock.loop = a.loop;
        break;
    case Op::Cue: {
        if (size_t(a.cursor) >= clip->cues.size())
            return {"invalid_cue"};
        const auto& cue = clip->cues[size_t(a.cursor)];
        if (preview)
            clock.seek(*clip, cue.time);
        else {
            InspectCue(*clip, int(a.cursor));
            SyncClipTransport();
        }
        auto& data = result.data.emplace<tcp::CueInfo>();
        data.sound = cue.kind == tour::CueKind::Sound;
        data.time = cue.time;
        data.truncated = cue.tag.size() >= data.tag.size();
        std::copy_n(
            cue.tag.data(), std::min(data.tag.size() - 1, cue.tag.size()), data.tag.begin());
        return result;
    }
    case Op::Select:
    case Op::Reload:
    case Op::SaveTags:
    case Op::DiscardTags:
    case Op::Inspect:
        break;
    default:
        return {"bad_request"};
    }
    if (!preview && a.animation != Op::Inspect && a.animation != Op::Select)
        SyncClipTransport();
    info.dirty = preview ? graph.Dirty() : m_cueEdits.contains(m_assetsSel);
    info.follow = m_followPreviewMotion;
    info.pose = preview ? m_graphPose : PrefabPlayingClip();
    const auto range = clock.window(*clip);
    info.begin = range.begin;
    info.end = range.end;
    info.tracks = clip->tracks.size();
    info.morphs = clip->blendShapes.size();
    if (size_t(clock.track) < info.tracks + info.morphs)
        info.track = clock.track;
    info.cues = clip->cues.size();
    info.playing = clock.playing;
    info.loop = clock.loop;
    info.seconds = clock.time;
    info.rate = clock.speed;
    return result;
}
} // namespace editor
