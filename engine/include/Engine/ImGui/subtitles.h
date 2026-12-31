// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Camera/camera_sequence.h>
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <imgui.h>
#include <string_view>

namespace tour {

enum class SubtitleBackdrop { Outline, DarkBox };

// Draw in the host's picture rectangle, in UI coordinates. This has no
// input region and runs after the scene's exposure, DoF and motion blur.
inline void DrawSubtitle(ImDrawList& draw,
                         ImVec2 origin,
                         ImVec2 extent,
                         const CameraSequence::Subtitle* cue,
                         ImU32 speakerColor = IM_COL32(189, 221, 255, 255),
                         SubtitleBackdrop backdrop = SubtitleBackdrop::Outline) {
    if (!cue || !(extent.x >= 64 && extent.y >= 48))
        return;
    auto* font = ImGui::GetFont();
    const float size = std::max(10.f, std::round(std::min(extent.y * .053f, extent.x * .028f)));
    const float width = extent.x * .84f;
    const float center = origin.x + extent.x * .5f;
    const float pad = size * .26f;
    float widest = 0;
    // Measure and emit with identical line breaks, including explicit breaks.
    // Keeping slices into the timed cue avoids a scratch string each frame.
    auto layout = [&](bool emit, float top) {
        float y = top;
        auto paragraph = [&](std::string_view text, float pixels, ImU32 color) {
            while (!text.empty()) {
                const auto row = text.substr(0, text.find('\n'));
                const char* first = row.data();
                const char* last = first + row.size();
                while (first < last) {
                    const char* end = font->CalcWordWrapPosition(pixels, first, last, width);
                    if (end <= first)
                        return;
                    const auto line = std::string_view(first, size_t(end - first));
                    const auto len = line.find_last_not_of(" \t\r") + 1;
                    if (len) {
                        const float w =
                            font->CalcTextSizeA(pixels, FLT_MAX, 0, first, first + len).x;
                        widest = std::max(widest, w);
                        if (emit) {
                            const float x = std::round(center - w * .5f);
                            const float baseline = std::round(y);
                            if (backdrop == SubtitleBackdrop::Outline) {
                                const float r = std::max(1.f, std::round(size * .038f));
                                for (const ImVec2 offset :
                                     {ImVec2{-r, 0}, ImVec2{r, 0}, ImVec2{0, -r}, ImVec2{0, r}})
                                    draw.AddText(font,
                                                 pixels,
                                                 {x + offset.x, baseline + offset.y},
                                                 IM_COL32(0, 0, 0, 220),
                                                 first,
                                                 first + len);
                            }
                            draw.AddText(font, pixels, {x, baseline}, color, first, first + len);
                        }
                        y += pixels * 1.08f;
                    }
                    first = end;
                    while (first < last && (*first == ' ' || *first == '\t'))
                        ++first;
                }
                if (row.size() == text.size())
                    break;
                text.remove_prefix(row.size() + 1);
            }
        };
        paragraph(cue->speaker, std::round(size * .7f), speakerColor);
        paragraph(cue->text, size, IM_COL32_WHITE);
        return y - top;
    };
    const float height = layout(false, 0);
    const float bottom = origin.y + extent.y * .91f;
    const float top = bottom - height;
    const float half = widest * .5f + 2 * pad;
    draw.PushClipRect(origin, {origin.x + extent.x, origin.y + extent.y}, true);
    if (backdrop == SubtitleBackdrop::DarkBox)
        draw.AddRectFilled({center - half, top - pad},
                           {center + half, bottom + pad},
                           IM_COL32(0, 0, 0, 184),
                           pad * .65f);
    layout(true, top);
    draw.PopClipRect();
}

} // namespace tour
