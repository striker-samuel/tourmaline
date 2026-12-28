// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "editor_brush_presets.h"
#include "editor_stroke.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <imgui.h>
#include <stb_image.h>
#include <string>

namespace editor {
bool NativeOpenFile(std::string& path, bool images, bool allFiles);

namespace brush {
// Convert once on import. Average the covered source texels for large
// images so a fine line cannot disappear between point samples.
inline bool ImportMask(const std::string& path, std::shared_ptr<const tour::brush::Alpha>& dst) {
    using tour::brush::Alpha;
    int w, h, channels;
    if (!stbi_info(path.c_str(), &w, &h, &channels) || w < 1 || h < 1 ||
        int64_t(w) * h > 64 * 1024 * 1024)
        return false;
    std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> src(
        stbi_load(path.c_str(), &w, &h, &channels, 2), stbi_image_free);
    if (!src)
        return false;
    auto image = std::make_shared<Alpha>();
    constexpr int n = Alpha::side;
    for (int j = 0; j < n; ++j) {
        for (int i = 0; i < n; ++i) {
            const int x0 = int(int64_t(i) * w / n), y0 = int(int64_t(j) * h / n);
            const int x1 = std::max(x0 + 1, int(int64_t(i + 1) * w / n));
            const int y1 = std::max(y0 + 1, int(int64_t(j + 1) * h / n));
            uint64_t sum = 0;
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x) {
                    const auto* px = src.get() + 2 * (y * w + x);
                    sum += px[0] * px[1];
                }
            const uint64_t scale = 255ull * (x1 - x0) * (y1 - y0);
            image->pixels[j * n + i] = uint8_t((sum + scale / 2) / scale);
        }
    }
    dst = image;
    return true;
}

inline bool ImportAlpha(const std::string& path, tour::brush::Tip& tip) {
    if (!ImportMask(path, tip.alpha))
        return false;
    tip.stencil = tour::brush::Stencil::None;
    return true;
}

inline void DrawFootprint(const tour::brush::Tip& tip,
                          float radius,
                          bool rake,
                          bool signedForce,
                          int size,
                          int scale = 2,
                          float hardness = 0,
                          const ImVec2* origin = nullptr) {
    const auto p = origin ? *origin : ImGui::GetCursorScreenPos();
    if (!origin)
        ImGui::Dummy({float(size * scale), float(size * scale)});
    if (!ImGui::IsItemVisible())
        return;
    const tour::brush::TipSampler sampler(tip);
    auto* dl = ImGui::GetWindowDrawList();
    for (int j = 0; j < size; ++j)
        for (int i = 0; i < size; ++i) {
            const float x = (2 * i + 1.f) / size - 1, z = (2 * j + 1.f) / size - 1;
            const float d = std::sqrt(x * x + z * z);
            const float r = hardness >= 1 ? 0 : (d - hardness) / (1 - hardness);
            const float f =
                d >= 1 ? 0 : sampler.influence(r, x, z, x * radius, z * radius, rake, signedForce);
            const int v = 18 + int(235 * std::clamp(std::abs(f), 0.f, 1.f));
            const ImVec2 a(p.x + scale * i, p.y + scale * j);
            dl->AddRectFilled(a,
                              {a.x + scale, a.y + scale},
                              f < 0 ? IM_COL32(2 * v, v, v / 2, 255) : IM_COL32(v, v, v, 255));
        }
}

// Shared by every terrain brush in the 2D and 3D Inspector. Keep numbers
// stationary as the handle moves, and allow precise direct entry.
inline void Value(const char* label,
                  float& value,
                  float lo,
                  float hi,
                  const char* format = "%.2f",
                  bool logarithmic = false) {
    const auto& style = ImGui::GetStyle();
    const float available = ImGui::GetContentRegionAvail().x;
    const float gap = style.ItemSpacing.x;
    const float field = ImGui::CalcTextSize("9999.99 m").x + 2 * style.FramePadding.x;
    const float labelWidth = ImGui::CalcTextSize("Hardness").x + gap;
    const bool stacked = available < field + labelWidth + 3 * gap + 48;
    ImGui::PushID(label);
    const float left = ImGui::GetCursorPosX();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    if (!stacked)
        ImGui::SameLine(left + labelWidth, 0);
    const float track = ImGui::GetContentRegionAvail().x - field - gap;
    if (track >= 32.f) {
        ImGui::SetNextItemWidth(track);
        ImGui::SliderFloat("##track",
                           &value,
                           lo,
                           hi,
                           "",
                           ImGuiSliderFlags_NoInput | ImGuiSliderFlags_NoRoundToFormat |
                               (logarithmic ? ImGuiSliderFlags_Logarithmic : 0));
        ImGui::SameLine();
    }
    ImGui::SetNextItemWidth(-1);
    float candidate = value;
    if (ImGui::DragFloat(
            "##number", &candidate, .01f, lo, hi, format, ImGuiSliderFlags_AlwaysClamp) &&
        std::isfinite(candidate))
        value = std::clamp(candidate, lo, hi);
    ImGui::SetItemTooltip("Drag or Ctrl-click to enter a value.");
    ImGui::PopID();
}

inline void DrawStrokePicker(Stroke& mode) {
    constexpr const char* names[] = {
        "Freehand", "Dot", "Drag dot", "Line", "Drag size", "Drag force"};
    constexpr const char* help[] = {"Follow the pointer with regularly spaced dabs.",
                                    "Stamp once at the press point on release.",
                                    "Move a single stamp to the release point.",
                                    "Connect press and release using the current spacing.",
                                    "Drag from the center to set a stamp radius (0.5 to 256 m).",
                                    "Drag one radius from the center for full strength."};
    ImGui::PushID(&mode);
    char label[64];
    std::snprintf(label, sizeof(label), "Stroke   %s###stroke", names[int(mode)]);
    if (ImGui::Button(label, {-1, 0}))
        ImGui::OpenPopup("Strokes");
    ImGui::SetItemTooltip("%s", help[int(mode)]);
    if (ImGui::BeginPopup("Strokes")) {
        const float u = ImGui::GetFontSize();
        auto hover = mode;
        for (int i = 0; i < IM_ARRAYSIZE(names); ++i) {
            if (i % 3)
                ImGui::SameLine();
            const auto p = ImGui::GetCursorScreenPos();
            const auto kind = Stroke(i);
            if (ImGui::Selectable(
                    names[i], kind == mode, ImGuiSelectableFlags_None, {6.f * u, 3.2f * u}))
                mode = kind;
            if (ImGui::IsItemHovered())
                hover = kind;
            auto* dl = ImGui::GetWindowDrawList();
            const auto ink = ImGui::GetColorU32(ImGuiCol_Text);
            const ImVec2 center(p.x + 3 * u, p.y + 2.1f * u);
            if (kind == Stroke::Freehand || kind == Stroke::Line) {
                for (int n = -4; n <= 4; ++n) {
                    const float y = kind == Stroke::Line ? -.16f * n : .55f * std::sin(.8f * n);
                    dl->AddCircleFilled({center.x + .5f * n * u, center.y + y * u}, .15f * u, ink);
                }
            } else if (kind == Stroke::DragSize) {
                dl->AddCircle(center, .8f * u, ink);
                dl->AddLine(center, {center.x + .8f * u, center.y}, ink);
            } else if (kind == Stroke::DragForce) {
                for (int n = -1; n <= 1; ++n)
                    dl->AddCircleFilled(
                        {center.x + n * 1.4f * u, center.y}, (.4f + .2f * n) * u, ink);
            } else {
                if (kind == Stroke::DragDot)
                    dl->AddLine({center.x - 2 * u, center.y}, center, ink);
                dl->AddCircleFilled(center, .48f * u, ink);
            }
        }
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 18.f * u);
        ImGui::TextUnformatted(help[int(hover)]);
        ImGui::PopTextWrapPos();
        ImGui::EndPopup();
    }
    ImGui::PopID();
}

// Y increases down the widget, as does positive Imbed. Show the real
// height mask at the right edge, including the sampler's feathered ends.
inline void DrawDepthPlacement(tour::brush::Tip& tip) {
    const float size = 7.f * ImGui::GetFontSize();
    const auto p = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("Depth placement", {size, size});
    // Anchor the conversion to the press value. Using the changing display
    // extent as an incremental gain made the same drag frame-rate dependent.
    const auto key = ImGui::GetItemID();
    auto* storage = ImGui::GetStateStorage();
    if (ImGui::IsItemActivated())
        storage->SetFloat(key, tip.imbed);
    if (ImGui::IsItemActive() && ImGui::IsMouseDragging(0)) {
        const float start = storage->GetFloat(key);
        const float scale = std::max(.01f, tip.depth + std::abs(start));
        tip.imbed = std::clamp(
            start + ImGui::GetMouseDragDelta().y * scale / (.44f * size), -4096.f, 4096.f);
    }
    if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(0))
        tip.imbed = 0;
    ImGui::SetItemTooltip("Drag vertically to shift the band. Double-click to center.");
    const float mid = p.y + size * .5f;
    const float scale = .44f * size / std::max(.01f, tip.depth + std::abs(tip.imbed));
    const ImVec2 center(p.x + size * .46f, mid + tip.imbed * scale);
    auto* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, {p.x + size, mid}, IM_COL32(179, 97, 24, 255));
    dl->AddRectFilled({p.x, mid}, {p.x + size, p.y + size}, IM_COL32(106, 57, 21, 255));
    dl->AddLine({p.x, mid}, {p.x + size, mid}, IM_COL32(32, 22, 16, 255), 2);
    dl->AddCircle(center, std::max(1.f, tip.depth * scale), IM_COL32_WHITE, 48, 2);
    dl->AddCircleFilled(center, 3.f, IM_COL32_WHITE);
    const tour::brush::TipSampler sampler(tip);
    for (int i = 0; i < 64; ++i) {
        const float y = p.y + size * i / 64;
        const int v = int(255 * sampler.depthMask((mid - y) / scale));
        dl->AddRectFilled(
            {p.x + size * .93f, y}, {p.x + size, y + size / 64 + 1}, IM_COL32(v, v, v, 255));
    }
}

inline void DrawTipControls(tour::brush::Tip& tip,
                            bool rake,
                            float radius,
                            bool allowDepth,
                            bool signedForce,
                            float hardness = 0) {
    using namespace tour::brush;
    constexpr const char* profiles[] = {"Smooth", "Bell", "Plateau", "Crease", "Linear"};
    constexpr const char* shapes[] = {"Off", "Square", "Chisel"};
    ImGui::PushID(&tip);
    const auto width = ImGui::GetContentRegionAvail().x;
    const auto gap = ImGui::GetStyle().ItemSpacing.x;
    const float w = std::max(40.f, std::floor((width - 2 * gap) / 3.f));
    // Keep the 2D canvas usable even at narrow dock widths. All three
    // slots open the same inspector with a live composite stamp.
    const auto slot = [&](const char* name, const char* value) {
        char label[80];
        std::snprintf(label, sizeof(label), "%s\n%s###%s", name, value, name);
        if (ImGui::Button(label, {w, 0}))
            ImGui::OpenPopup("Tip");
        ImGui::SetItemTooltip("Edit %s, depth and the combined brush footprint.", name);
    };
    ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_FrameBg));
    slot("Profile", profiles[int(tip.profile)]);
    ImGui::SameLine();
    slot("Alpha", tip.alpha ? "Image" : shapes[int(tip.stencil)]);
    ImGui::SameLine();
    slot("Texture", tip.texture ? "Image" : "Off");
    ImGui::PopStyleColor();

    ImGui::SetNextWindowSizeConstraints({320, 0},
                                        {360, ImGui::GetMainViewport()->WorkSize.y * .84f});
    if (ImGui::BeginPopup("Tip")) {
        ImGui::SeparatorText("Brush footprint");
        DrawFootprint(tip, radius, rake, signedForce, 40, 2, hardness);
        ImGui::SameLine();
        const auto p = ImGui::GetCursorScreenPos();
        const float span = std::max(110.f, ImGui::GetContentRegionAvail().x);
        ImGui::Dummy({span, 80});
        auto* dl = ImGui::GetWindowDrawList();
        const tour::brush::TipSampler sampler(tip);
        dl->AddRectFilled(p, {p.x + span, p.y + 80}, IM_COL32(17, 21, 24, 255));
        dl->AddLine({p.x, p.y + 59}, {p.x + span, p.y + 59}, IM_COL32(90, 95, 98, 255));
        ImVec2 prev;
        for (int i = 0; i <= 100; ++i) {
            const float f = sampler.falloff(std::abs(i - 50) * .02f, signedForce);
            const ImVec2 pt(p.x + span * i * .01f, p.y + 59 - 54 * f);
            if (i)
                dl->AddLine(
                    prev, pt, f < 0 ? IM_COL32(241, 159, 81, 255) : IM_COL32(98, 211, 198, 255), 2);
            prev = pt;
        }
        ImGui::SetItemTooltip(
            "Radial force before alpha and texture. Orange reverses the displacement.");
        ImGui::PushItemWidth(-116.f);
        int profile = int(tip.profile);
        if (ImGui::Combo("Profile", &profile, profiles, IM_ARRAYSIZE(profiles)))
            tip.profile = Profile(profile);
        constexpr auto clamp = ImGuiSliderFlags_AlwaysClamp;
        ImGui::SliderFloat("Focal shift", &tip.focus, -.95f, .95f, "%.2f", clamp);
        ImGui::SetItemTooltip("Negative values narrow the tip. Positive values broaden it.");
        if (allowDepth) {
            bool enabled = tip.depth > 0;
            if (ImGui::Checkbox("Depth mask", &enabled))
                tip.depth = enabled ? std::max(.1f, radius * .25f) : 0;
            ImGui::SetItemTooltip(
                "Protect slopes beyond this height band relative to each dab's center.");
            if (enabled) {
                DrawDepthPlacement(tip);
                ImGui::SameLine();
                ImGui::BeginGroup();
                ImGui::TextUnformatted("Height band");
                ImGui::Text("Top     %+.2f m", tip.depth - tip.imbed);
                ImGui::Text("Bottom  %+.2f m", -tip.depth - tip.imbed);
                if (ImGui::SmallButton("Center"))
                    tip.imbed = 0;
                ImGui::EndGroup();
                ImGui::DragFloat("Half depth", &tip.depth, .1f, .01f, 4096, "%.2f m", clamp);
                ImGui::DragFloat("Imbed", &tip.imbed, .1f, -4096, 4096, "%.2f m", clamp);
                ImGui::SetItemTooltip("Positive values move the band down into the surface.");
            }
        }
        ImGui::SeparatorText("Alpha");
        const auto import = [&](bool alpha) {
            std::string path;
            if (NativeOpenFile(path, true, false) &&
                !(alpha ? ImportAlpha(path, tip) : ImportMask(path, tip.texture)))
                ImGui::OpenPopup("Cannot read mask");
        };
        if (ImGui::BeginCombo("Shape", tip.alpha ? "Image" : shapes[int(tip.stencil)])) {
            for (int i = 0; i < IM_ARRAYSIZE(shapes); ++i)
                if (ImGui::Selectable(shapes[i], !tip.alpha && i == int(tip.stencil))) {
                    SelectStencil(tip, Stencil(i));
                }
            ImGui::EndCombo();
        }
        if (ImGui::Button("Import alpha..."))
            import(true);
        if (tip.alpha || tip.stencil != Stencil::None) {
            ImGui::SameLine();
            ImGui::Checkbox("Invert", &tip.invert);
        }
        if (rake) {
            ImGui::SliderInt("Teeth", &tip.teeth, 2, 24, "%d", clamp);
            ImGui::SliderFloat("Tooth width", &tip.width, .05f, 1, "%.2f", clamp);
        }
        if (rake || tip.alpha || tip.stencil != Stencil::None) {
            ImGui::Checkbox("Follow stroke", &tip.follow);
            ImGui::SliderFloat("Rotation", &tip.angle, -180, 180, "%.0f deg", clamp);
        }
        ImGui::SeparatorText("World texture");
        if (ImGui::Button("Import texture..."))
            import(false);
        if (tip.texture) {
            ImGui::SameLine();
            if (ImGui::Button("Clear texture"))
                tip.texture.reset();
            ImGui::DragFloat("Tile size", &tip.textureMeters, .25f, .1f, 40000.f, "%.2f m", clamp);
            ImGui::SliderFloat("Influence", &tip.textureMix, 0, 1, "%.2f", clamp);
        }
        ImGui::TextWrapped("White applies the brush. Black protects the surface. The texture "
                           "repeats in world space.");
        if (ImGui::BeginPopup("Cannot read mask")) {
            ImGui::TextUnformatted("Use a PNG, JPEG or TGA up to 64 megapixels.");
            ImGui::EndPopup();
        }
        ImGui::PopItemWidth();
        if (ImGui::Button("Reset tip"))
            tip = {};
        ImGui::SameLine();
        if (ImGui::Button("Done"))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    ImGui::PopID();
}
} // namespace brush
} // namespace editor
