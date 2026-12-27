// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_asset_inspect.h"
#include "editor_state_machine.h"
#include <filesystem>
#include <imgui.h>

namespace editor {
namespace {
bool resolveMotion(smvk::cache::AssetDatabase& registry,
                   const tour::StateMotion& motion,
                   tour::Clip& clip,
                   std::string& error) {
    std::string path;
    if (!motion.Valid() || !registry.PathForGuid(motion.guid, path) || path.empty() ||
        ClassifyBrowserInspector(path) != BrowserInspectorKind::AnimationClip) {
        error = "The animation clip is missing from the project registry.";
        return false;
    }
    tour::AnimDoc doc;
    if (!tour::LoadTourAnim(path, doc, error))
        return false;
    if (motion.clip >= doc.clips.size() || !(doc.clips[motion.clip].duration > 0) ||
        !std::isfinite(doc.clips[motion.clip].duration)) {
        error = "The requested clip is missing or has no duration.";
        return false;
    }
    clip = std::move(doc.clips[motion.clip]);
    return true;
}
} // namespace

void StateMachineGraphEditor::StopPreview() {
    m_player.reset();
    m_motionClip.reset();
    m_motionError.clear();
    m_inputs.clear();
    m_timeline = {};
}
bool StateMachineGraphEditor::BindMotion(smvk::cache::AssetDatabase& registry,
                                         std::string_view state,
                                         const tour::StateMotion* binding) {
    if (!m_hasDoc || m_doc.State(state) == UINT32_MAX)
        return false;
    const auto* old = m_doc.Motion(state);
    if (!binding) {
        if (old) {
            PushUndo();
            m_doc.motions.erase(std::string(state));
        }
        return true;
    }
    if (old && *old == *binding)
        return true;
    tour::Clip clip;
    if (!resolveMotion(registry, *binding, clip, m_motionError))
        return false;
    PushUndo();
    m_doc.motions[std::string(state)] = *binding;
    return true;
}

bool StateMachineGraphEditor::SetInput(std::string_view name, double value) {
    if (!m_player || !std::isfinite(value))
        return false;
    const auto index = m_doc.Parameter(name);
    if (index >= m_inputs.size())
        return false;
    bool ok = false;
    switch (m_doc.parameters[index].kind) {
    case tour::StateParamKind::Bool:
        ok = (value == 0 || value == 1) && m_player->SetBool(name, value != 0);
        break;
    case tour::StateParamKind::Integer:
        ok = value >= INT32_MIN && value <= INT32_MAX && std::trunc(value) == value &&
             m_player->SetInt(name, int32_t(value));
        break;
    case tour::StateParamKind::Float:
        ok = m_player->SetFloat(name, value);
        break;
    case tour::StateParamKind::Trigger:
        ok = value == 1 && m_player->Fire(name);
        break;
    }
    if (ok)
        m_inputs[index] = value;
    return ok;
}

bool StateMachineGraphEditor::Preview(smvk::cache::AssetDatabase& registry, bool reset, bool tick) {
    if (!m_hasDoc || m_doc.entry >= m_doc.states.size())
        return false;
    bool enter = reset || !m_player;
    if (enter) {
        StopPreview();
        m_player.emplace(m_doc);
        for (const auto& p : m_doc.parameters)
            m_inputs.push_back(p.initial);
    }
    if (tick) {
        enter = m_player->Tick().has_value() || enter;
        for (size_t i = 0; i < m_inputs.size(); i++)
            if (m_doc.parameters[i].kind == tour::StateParamKind::Trigger)
                m_inputs[i] = 0;
    }
    if (enter) {
        m_motionClip.reset();
        m_motionError.clear();
        m_timeline = {};
        m_track = 0;
        if (const auto* motion = m_player->CurrentMotion()) {
            tour::Clip clip;
            if (resolveMotion(registry, *motion, clip, m_motionError)) {
                m_motionClip.emplace(std::move(clip));
                m_timeline.loop = motion->loop;
                m_timeline.speed = motion->speed;
                m_timeline.play(*m_motionClip);
            }
        }
    }
    return m_motionError.empty();
}

void StateMachineGraphEditor::DrawPreview(smvk::cache::AssetDatabase& registry,
                                          const std::string& asset,
                                          int clip) {
    const int selected = m_canvas.selectedNode;
    if (selected > 0 && size_t(selected) <= m_doc.states.size()) {
        const auto& state = m_doc.states[selected - 1];
        ImGui::SeparatorText("Motion");
        const auto* old = m_doc.Motion(state);
        if (old) {
            auto next = *old;
            std::string path;
            registry.PathForGuid(next.guid, path);
            ImGui::TextWrapped(
                "%s  /  Clip %u",
                path.empty() ? "Missing" : std::filesystem::path(path).filename().string().c_str(),
                next.clip + 1);
            bool once = !next.loop;
            bool apply = ImGui::Checkbox("Play once", &once);
            next.loop = !once;
            // Keep the rate edit atomic. No reloading a clip per drag sample.
            ImGui::SameLine();
            ImGui::SetNextItemWidth(100);
            if (ImGui::InputDouble(
                    "Speed", &next.speed, 0, 0, "%.3f", ImGuiInputTextFlags_EnterReturnsTrue))
                apply = true;
            if (apply)
                BindMotion(registry, state, &next);
            if (ImGui::Button("Unbind"))
                BindMotion(registry, state, nullptr);
        }
        if (ClassifyBrowserInspector(asset) == BrowserInspectorKind::AnimationClip) {
            ImGui::TextWrapped("Selected %s  /  Clip %d",
                               std::filesystem::path(asset).filename().string().c_str(),
                               clip + 1);
            if (ImGui::Button("Bind selected clip")) {
                tour::StateMotion motion;
                motion.clip = uint32_t(clip);
                if (registry.GuidForPath(asset, motion.guid) && !motion.guid.empty())
                    BindMotion(registry, state, &motion);
                else
                    m_motionError = "Register the selected clip in the project first.";
            }
        } else
            ImGui::TextWrapped("Select a clip in the browser to bind it to this state.");
    }
    if (!m_motionError.empty())
        ImGui::TextWrapped("%s", m_motionError.c_str());
    ImGui::SeparatorText("Test transitions");
    if (ImGui::Button(m_player ? "Reset" : "Start preview"))
        Preview(registry, true, false);
    if (!m_player)
        return;
    ImGui::SameLine();
    if (ImGui::Button("Tick"))
        Preview(registry, false, true);
    ImGui::SameLine();
    if (ImGui::Button("Stop")) {
        StopPreview();
        return;
    }
    ImGui::Text("Active   %s", m_player->CurrentName().data());
    ImGui::PushID("live");
    for (size_t i = 0; i < m_inputs.size(); i++) {
        const auto& p = m_doc.parameters[i];
        const char* label = p.name.c_str();
        double v = m_inputs[i];
        if (p.kind == tour::StateParamKind::Bool) {
            bool value = v != 0;
            if (ImGui::Checkbox(label, &value))
                SetInput(label, value ? 1 : 0);
        } else if (p.kind == tour::StateParamKind::Trigger) {
            if (ImGui::Button(label))
                SetInput(label, 1);
            if (v != 0) {
                ImGui::SameLine();
                ImGui::TextDisabled("Armed");
            }
        } else if (p.kind == tour::StateParamKind::Integer) {
            int value = int(v);
            if (ImGui::InputInt(label, &value))
                SetInput(label, value);
        } else if (ImGui::InputDouble(label, &v, .1, 1, "%.3f"))
            SetInput(label, v);
    }
    if (m_motionClip) {
        const auto& clip = *m_motionClip;
        ImGui::TextWrapped("%s  /  %zu cues", clip.name.c_str(), clip.cues.size());
        m_timeline.advance(clip, ImGui::GetIO().DeltaTime);
        m_timeline.draw(clip);
        m_timeline.samples(clip, m_track);
    }
    ImGui::PopID();
}
} // namespace editor
