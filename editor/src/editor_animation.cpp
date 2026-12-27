// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_animation.h"
#include <array>
#include <imgui.h>
#include <string>

namespace editor {
bool ClipTimeline::draw(const tour::Clip& c) {
    bool changed = false;
    if (ImGui::Button(playing ? "Pause" : "Play")) {
        if (playing)
            playing = false;
        else
            play(c);
        changed = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("Start")) {
        seek(c, 0);
        changed = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("-1 frame")) {
        step(c, false);
        changed = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("+1 frame")) {
        step(c, true);
        changed = true;
    }
    ImGui::SameLine();
    changed |= ImGui::Checkbox("Loop", &loop);
    float rate = float(speed);
    ImGui::SetNextItemWidth(130);
    if (ImGui::DragFloat(
            "##speed", &rate, .01f, .05f, 4.f, "%.2fx", ImGuiSliderFlags_AlwaysClamp)) {
        speed = rate;
        changed = true;
    }
    ImGui::SameLine();
    ImGui::Text(
        "Frame %.0f / %.0f", std::floor(time * fps(c) + 1.e-7), std::ceil(c.duration * fps(c)));
    const double zero = 0;
    ImGui::SetNextItemWidth(-1);
    if (ImGui::SliderScalar("##cueSeconds",
                            ImGuiDataType_Double,
                            &time,
                            &zero,
                            &c.duration,
                            "%.4f s",
                            ImGuiSliderFlags_AlwaysClamp)) {
        playing = false;
        changed = true;
    }
    const auto left = ImGui::GetItemRectMin();
    const float width = ImGui::GetItemRectSize().x;
    ImGui::Dummy({width, 14});
    auto* list = ImGui::GetWindowDrawList();
    const float top = ImGui::GetItemRectMin().y;
    for (const auto& cue : c.cues) {
        const float x = left.x + width * float(cue.time / c.duration);
        const bool sound = cue.kind == tour::CueKind::Sound;
        const float y = top + (sound ? 0.f : 7.f);
        list->AddLine({x, y},
                      {x, y + 6},
                      sound ? IM_COL32(92, 192, 255, 255) : IM_COL32(255, 177, 80, 255),
                      3);
    }
    return changed;
}

void ClipTimeline::samples(const tour::Clip& clip, int& selected) const {
    const int tracks = int(clip.tracks.size()), total = tracks + int(clip.blendShapes.size());
    if (!total)
        return;
    selected = std::clamp(selected, 0, total - 1);
    const auto label = [&](int i) {
        if (i >= tracks) {
            const auto& t = clip.blendShapes[i - tracks];
            return std::string("Morph ") + std::to_string(t.node) + "." + std::to_string(t.target) +
                   " " + t.name;
        }
        const auto& t = clip.tracks[i];
        return std::to_string(t.joint) + " " + t.name +
               (t.channel == tour::Channel::Rotate  ? "  Rotation"
                : t.channel == tour::Channel::Scale ? "  Scale"
                                                    : "  Translation");
    };
    ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo("##track", label(selected).c_str())) {
        for (int i = 0; i < total; ++i) {
            ImGui::PushID(i);
            if (ImGui::Selectable(label(i).c_str(), selected == i))
                selected = i;
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    const bool morph = selected >= tracks;
    const auto sample = [&](double t) {
        if (morph)
            return glm::vec4(
                tour::SampleBlendShape(clip.blendShapes[selected - tracks], t), 0, 0, 0);
        return tour::SampleTrack(clip.tracks[selected], t);
    };
    const int n = morph ? 1 : clip.tracks[selected].channel == tour::Channel::Rotate ? 4 : 3;
    constexpr ImU32 colors[] = {IM_COL32(255, 119, 111, 255),
                                IM_COL32(140, 224, 142, 255),
                                IM_COL32(105, 183, 255, 255),
                                IM_COL32(239, 195, 114, 255)};
    auto value = sample(time);
    for (int k = 0; k < n; ++k) {
        if (k)
            ImGui::SameLine();
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(colors[k]),
                           "%c %.3f",
                           morph ? 'W' : "XYZW"[k],
                           value[k]);
    }
    if (!(clip.duration > 0) || !std::isfinite(clip.duration))
        return;
    ImGui::Dummy({std::max(8.f, ImGui::GetContentRegionAvail().x), 92});
    if (!ImGui::IsItemVisible())
        return;
    const auto lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
    auto* draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(lo, hi, ImGui::GetColorU32(ImGuiCol_FrameBg), 4);
    std::array<glm::vec4, 161> points;
    float low = FLT_MAX, high = -FLT_MAX;
    for (size_t i = 0; i < points.size(); ++i) {
        points[i] = sample(clip.duration * (double(i) / (points.size() - 1)));
        for (int k = 0; k < n; ++k) {
            if (!std::isfinite(points[i][k]))
                return;
            low = std::min(low, points[i][k]);
            high = std::max(high, points[i][k]);
        }
    }
    for (int k = 0; k < n; ++k) {
        ImVec2 prev;
        for (size_t i = 0; i < points.size(); ++i) {
            float y = high > low ? float((double(points[i][k]) - low) / (double(high) - low)) : .5f;
            ImVec2 p(lo.x + (hi.x - lo.x) * float(i) / (points.size() - 1),
                     hi.y - 5 - (hi.y - lo.y - 10) * y);
            if (i)
                draw->AddLine(prev, p, colors[k], 1.5f);
            prev = p;
        }
    }
    float x = lo.x + (hi.x - lo.x) * float(time / clip.duration);
    draw->AddLine({x, lo.y}, {x, hi.y}, IM_COL32_WHITE, 1.5f);
}
} // namespace editor
