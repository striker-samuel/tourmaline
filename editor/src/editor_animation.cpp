// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_animation.h"
#include <array>
#include <imgui.h>
#include <string>

namespace editor {
ClipTimeline::Input ClipTimeline::draw(const tour::Clip& c, int selectedCue) {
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
    auto input = cueTrack(c, selectedCue);
    input.changed |= changed;
    return input;
}

ClipTimeline::Input ClipTimeline::cueTrack(const tour::Clip& c, int selectedCue) {
    Input input;
    if (c.cues.empty() || !(c.duration > 0) || !std::isfinite(c.duration))
        return input;

    // One active item owns the drag even outside the strip. Resolve the lane
    // and marker on press only so crossing a second tag cannot select it.
    const float lane = ImGui::GetTextLineHeight() + 2;
    const float width = std::max(1.f, ImGui::GetContentRegionAvail().x - 1);
    ImGui::InvisibleButton("##cueTrack", {width, 2 * lane});
    const auto origin = ImGui::GetItemRectMin();
    const float pad = std::min(width * .25f, lane * .4f);
    const float span = width - 2 * pad;
    const auto xAt = [&](double t) { return origin.x + pad + span * float(t / c.duration); };
    const auto& io = ImGui::GetIO();
    const float x = io.MousePos.x;
    const bool hovered = ImGui::IsItemHovered();
    const bool dragging = ImGui::IsItemActive() && ImGui::IsMouseDragging(0);
    const bool soundLane = io.MousePos.y < origin.y + lane;
    const auto sound = [](const auto& cue) { return cue.kind == tour::CueKind::Sound; };

    int hit = -1;
    if (hovered && !dragging) {
        float closest = .55f * lane;
        // Start after the current row to cycle through coincident tags.
        for (int n = 0; n < int(c.cues.size()); ++n) {
            const int i = (selectedCue + 1 + n) % int(c.cues.size());
            const auto& cue = c.cues[size_t(i)];
            const float distance = std::abs(xAt(cue.time) - x);
            if (sound(cue) == soundLane && distance < closest) {
                hit = i;
                closest = distance;
            }
        }
    }

    if (ImGui::IsItemActivated() && hit >= 0) {
        selectedCue = input.pickedCue = hit;
        seek(c, c.cues[size_t(hit)].time);
        input.changed = true;
    } else if (ImGui::IsItemActivated() || dragging) {
        const double seconds = c.duration * std::clamp(double(x - xAt(0)) / span, 0., 1.);
        const double frame = std::round(seconds * fps(c)) / fps(c);
        // Keep a fractional final frame reachable.
        const double snapped =
            c.duration - seconds < std::abs(frame - seconds) ? c.duration : frame;
        seek(c, io.KeyShift ? seconds : snapped);
        input.changed = true;
    }

    auto* list = ImGui::GetWindowDrawList();
    for (int row = 0; row < 2; ++row) {
        const float y = origin.y + row * lane;
        list->AddRectFilled(
            {origin.x, y}, {origin.x + width, y + lane - 1}, ImGui::GetColorU32(ImGuiCol_FrameBg));
    }
    const auto indicator = ImGui::GetColorU32(ImGuiCol_Text);
    list->AddLine({xAt(time), origin.y}, {xAt(time), origin.y + 2 * lane}, indicator);
    for (int i = 0; i < int(c.cues.size()); ++i) {
        const auto& cue = c.cues[size_t(i)];
        const float cx = xAt(cue.time);
        const float y = origin.y + (sound(cue) ? 0.f : lane);
        list->AddRectFilled({cx - 2, y + 2},
                            {cx + 2, y + lane - 3},
                            sound(cue) ? IM_COL32(92, 192, 255, 255) : IM_COL32(255, 177, 80, 255));
        if (i == selectedCue || i == hit)
            list->AddRect({cx - 4, y}, {cx + 4, y + lane - 1}, indicator);
    }
    if (dragging || hit >= 0) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        if (dragging)
            ImGui::SetTooltip("%.5f s   %s", time, io.KeyShift ? "Free" : "Frame snap");
        else {
            const auto& cue = c.cues[size_t(hit)];
            ImGui::SetTooltip(
                "%s   %.5f s   %s\nClick to seek, drag to scrub. Shift disables frame snap.",
                sound(cue) ? "Sound" : "Effect",
                cue.time,
                cue.tag.c_str());
        }
    }
    return input;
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
