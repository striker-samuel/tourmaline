// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/Profile/gpu_trace.h>
#include <Engine/Profile/profile.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <imgui.h>

namespace tour::profiler {
namespace {
bool Valid(float value) {
    return value >= 0.f && std::isfinite(value);
}
} // namespace

void GpuTrace::Draw(bool interactive, bool sidebarOpen) {
    constexpr ImU32 white = IM_COL32(249, 249, 249, 255);
    constexpr ImU32 gray = IM_COL32(195, 195, 195, 255);
    constexpr ImU32 dim = IM_COL32(133, 133, 133, 255);
    constexpr float budget = BudgetMs;
    const auto color = [](float v) -> ImU32 {
        if (!Valid(v))
            return dim;
        if (v > budget)
            return IM_COL32(255, 97, 97, 255);
        if (v >= .9f * budget)
            return IM_COL32(255, 225, 63, 255);
        return IM_COL32(117, 231, 102, 255);
    };
    const float scale = (std::max)(1.f, ImGui::GetFontSize() / 16.f);
    const auto px = [=](float d) { return std::round(scale * d); };
    const float pad = px(6), row = px(17), graphH = px(26), graphW = px(Capacity);
    const float width = px(164) + graphW + pad;
    const float body = graphH + (LaneCount - 1) * row;
    const float extra = interactive ? px(25) : (Held() ? px(19) : 0.f);
    const float compactHeight = body + 2 * pad + extra;
    // Stay clear of the right-hand settings panel and the optional histogram.
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float side = sidebarOpen && display.x >= width + 508.f ? 488.f : 0.f;
    const float bottom = FrameHistogramEnabled() ? 76.f : 0.f;
    const float available = display.y - bottom - compactHeight - 20.f;
    const float details = interactive && showPasses_ && available >= px(72)
                              ? (std::min)(available, px(220))
                              : 0.f;
    const ImVec2 size(width, compactHeight + details);
    ImGui::SetNextWindowPos(
        {display.x - side - 10.f, display.y - bottom - 10.f}, ImGuiCond_Always, {1, 1});
    ImGui::SetNextWindowSize(size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {px(4), px(2)});
    ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(10, 10, 10, 255));
    ImGui::PushStyleColor(ImGuiCol_Text, white);
    ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(52, 52, 52, 255));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(77, 77, 77, 255));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(98, 98, 98, 255));
    ImGui::PushStyleColor(ImGuiCol_NavCursor, white);
    ImGuiWindowFlags flags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoScrollWithMouse;
    if (!interactive)
        flags |= ImGuiWindowFlags_NoInputs;
    if (ImGui::Begin("##CompactGpuTrace", nullptr, flags)) {
        const ImVec2 pos = ImGui::GetWindowPos();
        const float top = pos.y + pad, left = pos.x + pad;
        const float gx = pos.x + px(164), pitch = graphW / Capacity;
        const float footer = top + body + px(4);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (interactive) {
            ImGui::SetCursorScreenPos({gx, top});
            ImGui::InvisibleButton("History", {graphW, body}, ImGuiButtonFlags_EnableNav);
            if (ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                const float u = std::clamp((ImGui::GetIO().MousePos.x - gx) / graphW, 0.f, 1.f);
                Select(int(u * Capacity));
            }
            if (ImGui::IsItemFocused()) {
                if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow))
                    Select(Index() - 1);
                if (ImGui::IsKeyPressed(ImGuiKey_RightArrow))
                    Select(Index() + 1);
            }
            ImGui::SetCursorScreenPos({gx + graphW - px(156), footer});
            if (ImGui::Button(showPasses_ ? "Less" : "Passes", {px(59), px(21)}))
                showPasses_ = !showPasses_;
            ImGui::SetCursorScreenPos({gx + graphW - px(95), footer});
            if (ImGui::Button("Peak", {px(45), px(21)}))
                HoldPeak();
            ImGui::SetCursorScreenPos({gx + graphW - px(46), footer});
            if (ImGui::Button(Held() ? "Live" : "Hold", {px(46), px(21)}))
                ToggleFreeze();
        }

        const auto& now = At(Index());
        const int start = Capacity - History().count;
        int largest = 0;
        for (int j = 1; j < LaneCount; ++j)
            if (Valid(now[j]) && now[j] > 0 && (!largest || now[j] > now[largest]))
                largest = j;
        constexpr const char* labels[LaneCount] = {
            "GPU frame", "Main", "Shadows", "Reflections", "Volumetrics",
            "Depth", "Cull / Hi-Z", "GI / AO", "Post FX", "Other"};
        const float ceiling = budget * 1.5f;
        const auto x = [&](int i) { return gx + (i + .5f) * pitch; };
        const auto y = [&](float ms) {
            return top + graphH - px(1) -
                   std::round((graphH - px(2)) * (std::min)(1.f, ms / ceiling));
        };
        // A 0.2 ms pass would be less than one pixel tall at the frame
        // scale. Keep all pass rows comparable, doubling the range only
        // when a visible sample needs it. Scrubbing never rescales them.
        float passRange = .5f;
        for (int i = start; i < Capacity; ++i) {
            const auto& sample = At(i);
            for (int j = Main; j < LaneCount; ++j)
                while (sample[j] > passRange)
                    passRange *= 2.f;
            const float v = sample[Frame];
            if (Valid(v))
                dl->AddRectFilled({gx + std::round(i * pitch), y(v)},
                                  {gx + std::round((i + 1) * pitch), top + graphH},
                                  color(v));
        }
        for (float a = gx; a < gx + graphW; a += px(7))
            dl->AddRectFilled(
                {a, y(budget)}, {(std::min)(a + px(4), gx + graphW), y(budget) + 1}, white);

        char text[96];
        std::array<ImVec2, Capacity> points;
        for (int j = 0; j < LaneCount; ++j) {
            const float y0 = j ? top + graphH + (j - 1) * row : top;
            const float ty = std::floor(y0 + ((j ? row : graphH) - ImGui::GetFontSize()) * .5f);
            const bool mark = Held() && j && j == largest;
            const ImU32 ink = !Valid(now[j]) ? dim : (mark || !j ? white : gray);
            if (mark)
                dl->AddText({left, ty}, white, ">");
            dl->AddText({left + px(10), ty}, ink, labels[j]);
            if (!Valid(now[j]))
                std::snprintf(text, sizeof(text), "--");
            else if (now[j] >= 1000.f)
                std::snprintf(text, sizeof(text), ">=1 s");
            else
                std::snprintf(text, sizeof(text), now[j] < 100.f ? "%.2f ms" : "%.1f ms", now[j]);
            const float valueX = gx - px(8) - ImGui::CalcTextSize(text).x;
            dl->AddText({valueX, ty}, j ? ink : color(now[Frame]), text);
            if (!j)
                continue;

            // A missing query breaks the line rather than drawing a drop to zero.
            const auto point = [&](int i) {
                const float f = At(i)[j] / passRange;
                return ImVec2(x(i), y0 + row - px(2) - f * (row - px(3)));
            };
            const ImU32 line = mark ? white : gray;
            int n = 0;
            for (int i = start; i <= Capacity; ++i) {
                if (i < Capacity && Valid(At(i)[j])) {
                    points[n++] = point(i);
                } else {
                    if (n > 1)
                        dl->AddPolyline(points.data(), n, line, 0, px(1));
                    if (n == 1)
                        dl->AddCircleFilled(points[0], scale, line, 4);
                    n = 0;
                }
            }
            if (Held() && Valid(now[j])) {
                const ImVec2 p = point(Index());
                dl->AddRectFilled({p.x - px(2), p.y - px(2)}, {p.x + px(2), p.y + px(2)}, white);
            }
        }
        if (Held()) {
            const float a = std::floor(x(Index()));
            // Keep the frame bar's threshold color visible at the selection.
            const float end = top + graphH;
            dl->AddTriangleFilled(
                {a - px(3), end + px(3)}, {a, end - px(1)}, {a + px(3), end + px(3)}, white);
            dl->AddRectFilled({a, end + px(3)}, {a + 1, top + body}, white);
        }
        if (extra > 0) {
            const float ty = footer + (interactive ? px(2) : 0);
            const int age = Capacity - 1 - Index();
            if (Held() && age)
                std::snprintf(text, sizeof(text), "-%d frames", age);
            else if (Held())
                std::snprintf(text, sizeof(text), "Held");
            else
                std::snprintf(text, sizeof(text), "Live");
            dl->AddText({left, ty}, white, text);
            if (Valid(now[Frame])) {
                std::snprintf(text,
                              sizeof(text),
                              "%.2f ms %s",
                              std::abs(now[Frame] - budget),
                              now[Frame] > budget ? "over" : "under");
                dl->AddText({left + px(88), ty}, color(now[Frame]), text);
            } else {
                dl->AddText({left + px(88), ty}, dim, "No timestamp");
            }
        }
        if (details > 0) {
            ImGui::SetCursorScreenPos({left, pos.y + compactHeight});
            if (ImGui::SmallButton(slowestFirst_ ? "Slowest first" : "Pass order"))
                slowestFirst_ = !slowestFirst_;
            ImGui::SameLine();
            ImGui::TextDisabled("GPU passes can overlap");
            ImGui::SetCursorPosX(pad);
            if (ImGui::BeginChild("PassList", {width - 2 * pad, -pad})) {
                const auto passes = SelectedPasses();
                std::vector<const Pass*> rows;
                rows.reserve(passes.size());
                for (const auto& pass : passes)
                    rows.push_back(&pass);
                if (slowestFirst_)
                    std::stable_sort(rows.begin(), rows.end(), [](const Pass* a, const Pass* b) {
                        return a->ms > b->ms;
                    });
                if (rows.empty())
                    ImGui::TextDisabled("No pass timestamps");
                for (const auto* pass : rows) {
                    ImGui::Text("%6.2f ms", pass->ms);
                    ImGui::SameLine(px(82));
                    ImGui::TextDisabled("%s", labels[pass->lane]);
                    ImGui::SameLine(px(172));
                    ImGui::TextUnformatted(pass->name.c_str());
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("%s", pass->name.c_str());
                }
            }
            ImGui::EndChild();
        }
    }
    ImGui::End();
    ImGui::PopStyleColor(6);
    ImGui::PopStyleVar(5);
}
} // namespace tour::profiler
