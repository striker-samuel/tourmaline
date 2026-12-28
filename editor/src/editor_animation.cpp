// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_animation.h"
#include <array>
#include <cstdio>
#include <imgui.h>
#include <iterator>
#include <string>

namespace editor {
namespace {
template <typename F> void withKeys(const tour::Clip& c, int track, F fn) {
    if (size_t(track) < c.tracks.size())
        fn(c.tracks[track].keys);
    else if (size_t(track) - c.tracks.size() < c.blendShapes.size())
        fn(c.blendShapes[size_t(track) - c.tracks.size()].keys);
}

enum class Transport { Start, BackKey, Back, Play, Pause, Forward, ForwardKey, Loop, Fit };
bool transportButton(Transport icon, const char* label, const char* help, bool accent = false) {
    const float font = ImGui::GetFontSize();
    const float width = std::max(font * 2.45f, ImGui::CalcTextSize("Pause").x + 6.f);
    if (ImGui::GetCursorPosX() > ImGui::GetCursorStartPos().x &&
        ImGui::GetContentRegionAvail().x < width)
        ImGui::NewLine();
    const bool clicked = ImGui::InvisibleButton(label, {width, font * 2.55f});
    const auto lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
    auto* list = ImGui::GetWindowDrawList();
    const ImU32 ink = ImGui::GetColorU32(ImGuiCol_Text);
    if (accent || ImGui::IsItemHovered())
        list->AddRectFilled(
            lo, hi, ImGui::GetColorU32(accent ? ImGuiCol_ButtonActive : ImGuiCol_ButtonHovered), 3);
    const float x = .5f * (lo.x + hi.x), y = lo.y + .7f * font, r = .39f * font;
    list->AddText({x - .5f * ImGui::CalcTextSize(label).x, hi.y - 1.1f * font}, ink, label);
    const auto bar = [&](float dx) { list->AddLine({x + dx, y - r}, {x + dx, y + r}, ink, 2.f); };
    switch (icon) {
    case Transport::Loop:
        list->PathArcTo({x, y}, r, -1.3f, 3.9f);
        list->PathStroke(ink, 0, 1.7f);
        list->AddTriangleFilled({x - .95f * r, y - .2f * r},
                                {x - .05f * r, y - .5f * r},
                                {x - .45f * r, y - 1.3f * r},
                                ink);
        break;
    case Transport::Fit:
        bar(-r);
        bar(r);
        list->AddLine({x - .65f * r, y}, {x + .65f * r, y}, ink, 1.8f);
        break;
    case Transport::Pause:
        bar(-r * .45f);
        bar(r * .45f);
        break;
    case Transport::BackKey:
    case Transport::ForwardKey: {
        const float side = icon == Transport::BackKey ? -r : r;
        bar(side);
        list->AddQuadFilled({x - side, y},
                            {x - .25f * side, y - r},
                            {x + .5f * side, y},
                            {x - .25f * side, y + r},
                            ink);
        break;
    }
    default: {
        const float dir = icon == Transport::Play || icon == Transport::Forward ? r : -r;
        const float tail = icon == Transport::Start ? -.7f : -.6f;
        const float tip = icon == Transport::Start ? .4f : .91f;
        list->AddTriangleFilled(
            {x + dir * tail, y - r}, {x + dir * tail, y + r}, {x + dir * tip, y}, ink);
        if (icon == Transport::Start)
            bar(dir);
        else if (icon != Transport::Play)
            bar(-dir);
        break;
    }
    }
    ImGui::SetItemTooltip("%s", help);
    return clicked;
}

float gutter(float width) {
    return width >= ImGui::GetFontSize() * 10 ? ImGui::CalcTextSize("Sound").x + 14 : 0;
}
} // namespace

bool ClipTimeline::key(const tour::Clip& c, bool forward) {
    bool found = false;
    withKeys(c, track, [&](const auto& keys) {
        auto it =
            forward ? std::upper_bound(keys.begin(),
                                       keys.end(),
                                       time,
                                       [](double t, const auto& k) { return t < k.t; })
                    : std::lower_bound(keys.begin(), keys.end(), time, [](const auto& k, double t) {
                          return k.t < t;
                      });
        if (!forward) {
            if (it == keys.begin())
                return;
            --it;
        }
        if (it == keys.end() || it->t < 0 || it->t > c.duration)
            return;
        seek(c, it->t);
        found = true;
    });
    return found;
}

ClipTimeline::Input ClipTimeline::draw(const tour::Clip& c, int selectedCue) {
    bool changed = false;
    using T = Transport;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {3, 3});
    if (transportButton(T::Start, "Start", "Pause at the first frame")) {
        seek(c, 0);
        changed = true;
    }
    ImGui::SameLine();
    if (transportButton(T::BackKey, "-Key", "Previous key on this track"))
        changed |= key(c, false);
    ImGui::SameLine();
    if (transportButton(T::Back, "-1", "Previous frame")) {
        step(c, false);
        changed = true;
    }
    ImGui::SameLine();
    if (transportButton(playing ? T::Pause : T::Play,
                        playing ? "Pause" : "Play",
                        "Play or pause the preview",
                        playing)) {
        if (playing)
            playing = false;
        else
            play(c);
        changed = true;
    }
    ImGui::SameLine();
    if (transportButton(T::Forward, "+1", "Next frame")) {
        step(c, true);
        changed = true;
    }
    ImGui::SameLine();
    if (transportButton(T::ForwardKey, "+Key", "Next key on this track"))
        changed |= key(c, true);
    ImGui::SameLine();
    if (transportButton(T::Loop, "Loop", "Loop playback", loop)) {
        loop = !loop;
        changed = true;
    }
    ImGui::SameLine();
    if (transportButton(T::Fit, "Fit", "Show the complete take")) {
        fit();
        changed = true;
    }
    ImGui::PopStyleVar();
    const auto next = [](float width) {
        if (ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x + width <=
            ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x)
            ImGui::SameLine();
    };
    const float font = ImGui::GetFontSize();
    next(4.5f * font);
    float rate = float(speed);
    ImGui::SetNextItemWidth(4.5f * font);
    if (ImGui::DragFloat(
            "##speed", &rate, .01f, .05f, 4.f, "%.2fx", ImGuiSliderFlags_AlwaysClamp)) {
        speed = rate;
        changed = true;
    }
    ImGui::SetItemTooltip("Playback speed");
    next(6.5f * font);
    ImGui::SetNextItemWidth(6.5f * font);
    double seconds = time;
    if (ImGui::InputDouble(
            "##cueSeconds", &seconds, 0, 0, "%.4f s", ImGuiInputTextFlags_EnterReturnsTrue) &&
        std::isfinite(seconds)) {
        seek(c, seconds);
        changed = true;
    }
    ImGui::SetItemTooltip("Enter an exact time in seconds");
    char frame[64];
    std::snprintf(frame,
                  sizeof(frame),
                  "Frame %.0f / %.0f",
                  std::floor(time * fps(c) + 1.e-7),
                  std::floor(c.duration * fps(c) + 1.e-7));
    next(ImGui::CalcTextSize(frame).x);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(frame);
    auto input = cueTrack(c, selectedCue);
    input.changed |= changed;
    return input;
}

ClipTimeline::Input ClipTimeline::cueTrack(const tour::Clip& c, int selectedCue) {
    Input input;
    if (!(c.duration > 0) || !std::isfinite(c.duration))
        return input;

    // One active item owns the drag even outside the strip. Resolve the lane
    // and marker on press only so crossing a second tag cannot select it.
    const float lane = ImGui::GetTextLineHeight() + 6.f;
    const float width = std::max(1.f, ImGui::GetContentRegionAvail().x - 1);
    ImGui::InvisibleButton("##cueTrack",
                           {width, 4 * lane},
                           ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonMiddle);
    ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);
    const auto origin = ImGui::GetItemRectMin();
    const float labelWidth = gutter(width);
    const float pad = std::min(width * .25f, lane * .4f);
    const float left = origin.x + labelWidth + pad;
    const float span = width - labelWidth - 2 * pad;
    const auto& io = ImGui::GetIO();
    const float x = io.MousePos.x;
    const double position = std::clamp(double(x - left) / span, 0., 1.);
    const bool hovered = ImGui::IsItemHovered();
    const bool panDrag = ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Middle);
    const bool dragging = ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left);
    const bool pressed = ImGui::IsItemActivated() && ImGui::IsMouseDown(ImGuiMouseButton_Left);
    if (hovered && io.MouseWheel != 0) {
        zoom(c, position, std::pow(1.4, io.MouseWheel));
        input.changed = true;
    }
    if (panDrag) {
        pan(c, -io.MouseDelta.x * window(c).span() / span);
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        input.changed = true;
    }
    const auto view = window(c);
    const double seconds = view.begin + position * view.span();
    const auto xAt = [&](double t) { return left + span * float((t - view.begin) / view.span()); };
    const int row = hovered ? int((io.MousePos.y - origin.y) / lane) : -1;
    const auto cueRow = [](const auto& cue) { return cue.kind == tour::CueKind::Sound ? 2 : 3; };
    int hit = -1;
    if (row >= 2 && !dragging && !panDrag) {
        float closest = .48f * lane;
        // Start after the current row to cycle through coincident tags.
        for (int n = 0; n < int(c.cues.size()); ++n) {
            const int i = (std::max(-1, selectedCue) + 1 + n) % int(c.cues.size());
            const auto& cue = c.cues[size_t(i)];
            if (cue.time < view.begin || cue.time > view.end)
                continue;
            const float distance = std::abs(xAt(cue.time) - x);
            if (cueRow(cue) == row && distance < closest) {
                hit = i;
                closest = distance;
            }
        }
    }

    auto* list = ImGui::GetWindowDrawList();
    const auto ink = ImGui::GetColorU32(ImGuiCol_Text);
    const auto faint = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    const auto accent = ImGui::GetColorU32(ImGuiCol_CheckMark);
    const ImU32 colors[] = {faint, ink, IM_COL32(92, 192, 255, 255), IM_COL32(255, 177, 80, 255)};
    const char* labels[] = {"Frame", "Keys", "Sound", "Effect"};
    for (int i = 0; i < 4; ++i) {
        const float y = origin.y + i * lane;
        list->AddRectFilled(
            {origin.x, y}, {origin.x + width, y + lane - 1}, ImGui::GetColorU32(ImGuiCol_FrameBg));
        if (labelWidth)
            list->AddText({origin.x + 5, y + 2}, colors[i], labels[i]);
    }
    list->PushClipRect({origin.x + labelWidth, origin.y}, ImGui::GetItemRectMax(), true);
    // Graduations use whole authoring frames. Choose a 1/2/5 interval
    // large enough for a readable label and bound iteration for extreme clips.
    const double rate = fps(c);
    const double rawStep = std::max(1., view.span() * rate * lane * 3 / span);
    const double unit = std::pow(10., std::floor(std::log10(rawStep)));
    const double step = unit * (rawStep <= unit       ? 1
                                : rawStep <= 2 * unit ? 2
                                : rawStep <= 5 * unit ? 5
                                                      : 10);
    const double minor = step >= 5 && std::fmod(step, 5.) == 0 ? step / 5.
                         : step >= 2                           ? step / 2.
                                                               : 1;
    const double first = std::ceil(view.begin * rate / minor);
    for (int i = 0; i <= int(span) + 1; ++i) {
        const double f = (first + i) * minor;
        if (!(f <= view.end * rate))
            break;
        const float cx = xAt(f / rate);
        const bool major = std::fmod(f, step) == 0;
        list->AddLine(
            {cx, origin.y + (major ? .75f : .86f) * lane}, {cx, origin.y + lane - 1}, faint);
        if (!major)
            continue;
        list->AddLine({cx, origin.y + lane},
                      {cx, origin.y + 4 * lane},
                      ImGui::GetColorU32(ImGuiCol_Text, .095f));
        char label[32];
        std::snprintf(label, sizeof(label), "%.0f", f);
        const float w = ImGui::CalcTextSize(label).x;
        if (w <= span)
            list->AddText({std::clamp(cx - w / 2, left - 2, left + span - w + 2), origin.y - 1},
                          faint,
                          label);
    }

    double picked = -1;
    withKeys(c, track, [&](const auto& keys) {
        auto it = std::lower_bound(
            keys.begin(), keys.end(), view.begin, [](const auto& k, double t) { return k.t < t; });
        const float y = origin.y + 1.5f * lane, r = .21f * lane;
        // Merge densely sampled runs into a thin tick band instead of
        // overdrawing a row of solid diamonds. Picks use the original times.
        float last = left - lane;
        float nearest = .4f * lane;
        for (; it != keys.end() && it->t <= view.end; ++it) {
            const float cx = xAt(it->t);
            if (row == 1 && !dragging && !panDrag && std::abs(cx - x) < nearest) {
                picked = it->t;
                nearest = std::abs(cx - x);
            }
            if (cx - last < 2)
                continue;
            const auto nextKey = std::next(it);
            const float dx = nextKey == keys.end() ? lane : xAt(nextKey->t) - cx;
            if (dx < r * 2 || cx - last < r * 2)
                list->AddLine({cx, y - r * .6f}, {cx, y + r * .6f}, faint);
            else
                list->AddQuadFilled({cx - r, y}, {cx, y - r}, {cx + r, y}, {cx, y + r}, faint);
            last = cx;
        }
    });
    if (pressed && hit >= 0) {
        selectedCue = input.pickedCue = hit;
        seek(c, c.cues[size_t(hit)].time);
        input.changed = true;
    } else if (pressed && picked >= 0) {
        seek(c, picked);
        input.changed = true;
    } else if ((pressed && x >= left - pad) || dragging) {
        const double frame = std::round(seconds * rate) / rate;
        const double snapped =
            c.duration - seconds < std::abs(frame - seconds) ? c.duration : frame;
        seek(c, std::clamp(io.KeyShift ? seconds : snapped, view.begin, view.end));
        input.changed = true;
    }

    for (int i = 0; i < int(c.cues.size()); ++i) {
        const auto& cue = c.cues[size_t(i)];
        if (cue.time < view.begin || cue.time > view.end)
            continue;
        const float cx = xAt(cue.time);
        const float y = origin.y + cueRow(cue) * lane;
        list->AddRectFilled({cx - 2, y + 2}, {cx + 2, y + lane - 3}, colors[cueRow(cue)]);
        if (i == selectedCue || i == hit)
            list->AddRect({cx - 4, y}, {cx + 4, y + lane - 1}, ink);
    }
    if (time >= view.begin && time <= view.end) {
        const float px = xAt(time);
        const float marker = origin.y + lane - 1;
        list->AddLine({px, marker}, {px, origin.y + 4 * lane}, accent, 2);
        list->AddTriangleFilled(
            {px - 5, marker - 4}, {px + 5, marker - 4}, {px, marker + 3}, accent);
    }
    list->PopClipRect();
    if (dragging || hit >= 0 || picked >= 0) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        if (dragging)
            ImGui::SetTooltip("%.5f s   %s", time, io.KeyShift ? "Free" : "Frame snap");
        else if (picked >= 0)
            ImGui::SetTooltip("Source key   %.5f s", picked);
        else {
            const auto& cue = c.cues[size_t(hit)];
            ImGui::SetTooltip(
                "%s   %.5f s   %s\nClick to seek, drag to scrub. Shift disables frame snap.",
                labels[cueRow(cue)],
                cue.time,
                cue.tag.c_str());
        }
    } else if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
        ImGui::SetTooltip("%.4f s   Frame %.2f\nDrag to scrub, Shift for free timing.\nWheel to "
                          "zoom, middle drag to pan.",
                          seconds,
                          seconds * rate);
    return input;
}

bool ClipTimeline::samples(const tour::Clip& clip) {
    int& selected = track;
    int original = track;
    const int tracks = int(clip.tracks.size()), total = tracks + int(clip.blendShapes.size());
    if (!total)
        return selected != original;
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
        ImGuiListClipper clipper;
        clipper.Begin(total);
        clipper.IncludeItemByIndex(selected);
        while (clipper.Step())
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                ImGui::PushID(i);
                if (ImGui::Selectable(label(i).c_str(), selected == i))
                    selected = i;
                if (selected == i)
                    ImGui::SetItemDefaultFocus();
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
        return selected != original;
    ImGui::Dummy({std::max(8.f, ImGui::GetContentRegionAvail().x), 92});
    if (!ImGui::IsItemVisible())
        return selected != original;
    const auto view = window(clip);
    auto lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
    const float pad = (ImGui::GetTextLineHeight() + 6) * .4f;
    if (hi.x - lo.x < 2 * pad + 2)
        return selected != original;
    lo.x += gutter(hi.x - lo.x) + pad;
    hi.x -= pad + 1;
    auto* draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(lo, hi, ImGui::GetColorU32(ImGuiCol_FrameBg), 4);
    std::array<glm::vec4, 161> points;
    float low = FLT_MAX, high = -FLT_MAX;
    for (size_t i = 0; i < points.size(); ++i) {
        points[i] = sample(view.begin + view.span() * (double(i) / (points.size() - 1)));
        for (int k = 0; k < n; ++k) {
            if (!std::isfinite(points[i][k]))
                return selected != original;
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
    if (time >= view.begin && time <= view.end) {
        float x = lo.x + (hi.x - lo.x) * float((time - view.begin) / view.span());
        draw->AddLine({x, lo.y}, {x, hi.y}, ImGui::GetColorU32(ImGuiCol_CheckMark), 1.5f);
    }
    return selected != original;
}
} // namespace editor
